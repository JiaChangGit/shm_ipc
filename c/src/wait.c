#include "internal.h"

#include <errno.h>

#define IPC_SPIN_MIN 16U
#define IPC_SPIN_MAX 16384U
#define IPC_CONTROL_INTERVAL_NS UINT64_C(50000000)

static uint64_t mix64(uint64_t value)
{
    uint64_t z = value + UINT64_C(0x9e3779b97f4a7c15);
    z = (z ^ (z >> 30U)) * UINT64_C(0xbf58476d1ce4e5b9);
    z = (z ^ (z >> 27U)) * UINT64_C(0x94d049bb133111eb);
    return z ^ (z >> 31U);
}

void ipc_spin_init(ipc_spin_state *spin)
{
    spin->limit = 256U;
    spin->waits = 0;
}

uint32_t ipc_spin_limit(ipc_spin_state *spin)
{
    spin->waits += 1U;
    return spin->waits % 32U == 0U ? IPC_SPIN_MAX : spin->limit;
}

void ipc_spin_feedback(ipc_spin_state *spin, bool satisfied, uint32_t spins)
{
    uint64_t next;
    if (satisfied) {
        next = (UINT64_C(3) * spin->limit + UINT64_C(2) * spins + 16U) / 4U;
        if (next < IPC_SPIN_MIN) {
            next = IPC_SPIN_MIN;
        }
        if (next > IPC_SPIN_MAX) {
            next = IPC_SPIN_MAX;
        }
    } else {
        next = spin->limit / 2U;
        if (next < IPC_SPIN_MIN) {
            next = IPC_SPIN_MIN;
        }
    }
    spin->limit = (uint32_t)next;
}

void ipc_wait_initialize(ipc_endpoint *endpoint)
{
    ipc_spin_init(&endpoint->spin);
    endpoint->wait_stats.spin_limit_final =
        endpoint->region.config.notify_mode == IPC_NOTIFY_POLL ? 0U :
        (endpoint->opts.spin_auto ? endpoint->spin.limit : endpoint->opts.spin_limit);
    endpoint->chaos_state = mix64(endpoint->opts.chaos_seed ^ (uint64_t)endpoint->role);
}

static void sleep_nanoseconds(uint64_t nanoseconds)
{
    const struct timespec duration = {
        .tv_sec = (time_t)(nanoseconds / UINT64_C(1000000000)),
        .tv_nsec = (long)(nanoseconds % UINT64_C(1000000000))
    };
    (void)ipc_sys_clock_nanosleep(CLOCK_MONOTONIC, 0, &duration, NULL);
}

void ipc_hook(ipc_endpoint *endpoint, ipc_hook_point point)
{
    if (endpoint->crash_enabled && point == endpoint->crash_point) {
        uint64_t count;
        if (point == IPC_HOOK_BEFORE_WAIT) {
            count = ++endpoint->crash_wait_count;
        } else if (endpoint->role == IPC_ROLE_PRODUCER) {
            count = endpoint->tail_local + (uint64_t)endpoint->staged
                - endpoint->region.config.initial_position;
            if (point == IPC_HOOK_BEFORE_SLOT_WRITE) {
                ++count;
            }
        } else {
            count = endpoint->head_local + (uint64_t)endpoint->deferred
                - endpoint->region.config.initial_position;
            if (point == IPC_HOOK_BEFORE_SLOT_READ) {
                ++count;
            }
        }
        if (count >= endpoint->crash_n) {
            (void)ipc_sys_kill(ipc_sys_getpid(), SIGKILL);
        }
    }
    if (endpoint->opts.chaos_enabled) {
        endpoint->chaos_state = mix64(endpoint->chaos_state);
        if ((endpoint->chaos_state & UINT64_C(63)) == 0) {
            const uint64_t microseconds = (endpoint->chaos_state >> 8U) % UINT64_C(2000);
            sleep_nanoseconds(microseconds * UINT64_C(1000));
        }
    }
    if (point == IPC_HOOK_PRE_WAIT && !endpoint->pre_wait_sleep_done) {
        endpoint->pre_wait_sleep_done = true;
        if (endpoint->opts.pre_wait_sleep_ms != 0U) {
            sleep_nanoseconds((uint64_t)endpoint->opts.pre_wait_sleep_ms * UINT64_C(1000000));
        }
    }
}

static int notify(ipc_endpoint *endpoint, bool not_empty)
{
    _Atomic uint32_t *epoch = not_empty ? endpoint->ne_epoch : endpoint->nf_epoch;
    _Atomic uint32_t *waiters = not_empty ? endpoint->ne_waiters : endpoint->nf_waiters;
    endpoint->wait_stats.flushes += 1U;
    if (endpoint->region.config.notify_mode == IPC_NOTIFY_POLL) {
        return IPC_OK;
    }
    if (endpoint->region.config.notify_mode == IPC_NOTIFY_COND &&
        atomic_load_explicit(waiters, memory_order_seq_cst) == 0U) {
        return IPC_OK;
    }
    (void)atomic_fetch_add_explicit(epoch, 1U, memory_order_release);
    endpoint->wait_stats.futex_wakes += 1U;
    const int result = ipc_sys_futex_wake(epoch, 1);
    ipc_hook(endpoint, IPC_HOOK_AFTER_WAKE);
    return result < 0 ? IPC_SYSTEM_ERROR : IPC_OK;
}

int ipc_notify_not_empty(ipc_endpoint *endpoint)
{
    return notify(endpoint, true);
}

int ipc_notify_not_full(ipc_endpoint *endpoint)
{
    return notify(endpoint, false);
}

static bool ready(ipc_endpoint *endpoint, bool readable)
{
    /* state 先於位置欄位；錯誤與終止也算 ready，由下一次資料操作回報。 */
    const uint32_t state = atomic_load_explicit(endpoint->state, memory_order_acquire);
    const bool conditional = endpoint->region.config.notify_mode == IPC_NOTIFY_COND;
    uint64_t peer;
    if (readable) {
        if (state != IPC_STATE_RUNNING && state != IPC_STATE_STOPPING &&
            state != IPC_STATE_DRAINING) {
            return true;
        }
        if (conditional) {
            peer = atomic_load_explicit(endpoint->tail, memory_order_seq_cst);
        } else {
            peer = atomic_load_explicit(endpoint->tail, memory_order_acquire);
        }
        const uint64_t position = endpoint->head_local + (uint64_t)endpoint->deferred;
        const uint64_t available = peer - position;
        if (available > (uint64_t)(endpoint->region.config.capacity - endpoint->deferred)) {
            return true;
        }
        return available != 0U || state == IPC_STATE_DRAINING;
    }
    if (state != IPC_STATE_RUNNING) {
        return true;
    }
    if (conditional) {
        peer = atomic_load_explicit(endpoint->head, memory_order_seq_cst);
    } else {
        peer = atomic_load_explicit(endpoint->head, memory_order_acquire);
    }
    const uint64_t position = endpoint->tail_local + (uint64_t)endpoint->staged;
    const uint64_t used = position - peer;
    if (used > (uint64_t)endpoint->region.config.capacity || used < endpoint->staged) {
        return true;
    }
    return used < endpoint->region.config.capacity;
}

static int monotonic_ns(uint64_t *value)
{
    struct timespec now;
    if (ipc_sys_clock_gettime(CLOCK_MONOTONIC, &now) != 0) {
        return IPC_SYSTEM_ERROR;
    }
    *value = (uint64_t)now.tv_sec * UINT64_C(1000000000) + (uint64_t)now.tv_nsec;
    return IPC_OK;
}

static int check_control(ipc_endpoint *endpoint)
{
    struct pollfd event = {
        .fd = endpoint->opts.control_fd,
        .events = POLLIN | POLLRDHUP,
        .revents = 0
    };
    const int result = ipc_sys_poll(&event, 1, 0);
    if (result < 0 || (event.revents & POLLNVAL) != 0) {
        return IPC_SYSTEM_ERROR;
    }
    if ((event.revents & (POLLHUP | POLLRDHUP | POLLERR)) != 0) {
        return IPC_PEER_LOST;
    }
    /* POLLIN 包含尚待控制層解碼的 packet，也可能是零長度 packet。
     * 不讀取或 peek frame；Linux 的 HUP/RDHUP 才表示連線結束。
     */
    return IPC_OK;
}

static void spin_feedback(ipc_endpoint *endpoint, bool satisfied, uint32_t spins)
{
    if (endpoint->opts.spin_auto && endpoint->region.config.notify_mode != IPC_NOTIFY_POLL) {
        ipc_spin_feedback(&endpoint->spin, satisfied, spins);
        endpoint->wait_stats.spin_limit_final = endpoint->spin.limit;
    }
}

static int wait_common(ipc_endpoint *endpoint, uint64_t deadline_ns, bool readable)
{
    _Atomic uint32_t *epoch;
    _Atomic uint32_t *waiters;
    uint64_t now = 0;
    uint64_t last_control_check = 0;
    uint32_t spins = 0;
    uint32_t limit;
    bool registered = false;
    bool conditional;
    bool polling;
    int status;
    if (endpoint == NULL) {
        return IPC_INVALID_ARGUMENT;
    }
    if (endpoint->role != (readable ? IPC_ROLE_CONSUMER : IPC_ROLE_PRODUCER)) {
        return IPC_INVALID_STATE;
    }
    status = readable ? ipc_recv_flush(endpoint) : ipc_send_flush(endpoint);
    if (status != IPC_OK) {
        return status;
    }
    conditional = endpoint->region.config.notify_mode == IPC_NOTIFY_COND;
    polling = endpoint->region.config.notify_mode == IPC_NOTIFY_POLL;
    epoch = readable ? endpoint->ne_epoch : endpoint->nf_epoch;
    waiters = readable ? endpoint->ne_waiters : endpoint->nf_waiters;
    limit = endpoint->opts.spin_auto && !polling ? ipc_spin_limit(&endpoint->spin) :
                                                endpoint->opts.spin_limit;
    status = monotonic_ns(&now);
    if (status != IPC_OK) {
        goto cleanup;
    }
    for (;;) {
        if (ready(endpoint, readable)) {
            spin_feedback(endpoint, true, spins);
            status = IPC_OK;
            goto cleanup;
        }
        if ((spins & 1023U) == 0U || (!polling && spins >= limit)) {
            status = monotonic_ns(&now);
            if (status != IPC_OK) {
                goto cleanup;
            }
        }
        if (now >= deadline_ns) {
            status = IPC_TIMEOUT;
            goto cleanup;
        }
        if (endpoint->opts.control_fd >= 0 &&
            now - last_control_check >= IPC_CONTROL_INTERVAL_NS) {
            status = check_control(endpoint);
            last_control_check = now;
            if (status != IPC_OK) {
                goto cleanup;
            }
        }
        if (polling || spins < limit) {
            __builtin_ia32_pause();
            spins += 1U;
            endpoint->wait_stats.spins += 1U;
            continue;
        }
        spin_feedback(endpoint, false, spins);
        if (conditional) {
            atomic_store_explicit(waiters, 1U, memory_order_seq_cst);
            registered = true;
        }
        const uint32_t expected = atomic_load_explicit(epoch, memory_order_acquire);
        if (ready(endpoint, readable)) {
            status = IPC_OK;
            goto cleanup;
        }
        ipc_hook(endpoint, IPC_HOOK_PRE_WAIT);
        ipc_hook(endpoint, IPC_HOOK_BEFORE_WAIT);
        /* Hook 與 signal 的時間不能延長原期限。控制 fd 有效時切片最多 50ms。 */
        status = monotonic_ns(&now);
        if (status != IPC_OK) {
            goto cleanup;
        }
        if (now >= deadline_ns) {
            status = IPC_TIMEOUT;
            goto cleanup;
        }
        if (endpoint->opts.control_fd >= 0 &&
            now - last_control_check >= IPC_CONTROL_INTERVAL_NS) {
            status = check_control(endpoint);
            last_control_check = now;
            if (status != IPC_OK) {
                goto cleanup;
            }
        }
        uint64_t slice = (uint64_t)endpoint->opts.wait_slice_ms * UINT64_C(1000000);
        if (slice > deadline_ns - now) {
            slice = deadline_ns - now;
        }
        if (endpoint->opts.control_fd >= 0 && slice > IPC_CONTROL_INTERVAL_NS) {
            slice = IPC_CONTROL_INTERVAL_NS;
        }
        const struct timespec timeout = {
            .tv_sec = (time_t)(slice / UINT64_C(1000000000)),
            .tv_nsec = (long)(slice % UINT64_C(1000000000))
        };
        endpoint->wait_stats.futex_waits += 1U;
        const int result = ipc_sys_futex_wait(epoch, expected, &timeout);
        const int error = errno;
        if (registered) {
            atomic_store_explicit(waiters, 0U, memory_order_release);
            registered = false;
        }
        endpoint->wait_stats.woke_from_futex = true;
        if (result < 0) {
            if (error == EAGAIN) {
                endpoint->wait_stats.futex_eagain += 1U;
            } else if (error == EINTR) {
                endpoint->wait_stats.futex_eintr += 1U;
            } else if (error == ETIMEDOUT) {
                endpoint->wait_stats.slice_timeouts += 1U;
                if (ready(endpoint, readable)) {
                    endpoint->wait_stats.late_ready += 1U;
                }
            } else {
                status = IPC_SYSTEM_ERROR;
                goto cleanup;
            }
        }
        spins = 0;
    }
cleanup:
    if (registered) {
        atomic_store_explicit(waiters, 0U, memory_order_release);
    }
    if (status == IPC_TIMEOUT) {
        endpoint->wait_stats.op_timeouts += 1U;
    }
    return status;
}

int ipc_wait_writable(ipc_endpoint *endpoint, uint64_t deadline_ns)
{
    return wait_common(endpoint, deadline_ns, false);
}

int ipc_wait_readable(ipc_endpoint *endpoint, uint64_t deadline_ns)
{
    return wait_common(endpoint, deadline_ns, true);
}

int ipc_send_until(ipc_endpoint *endpoint, const void *data, uint32_t len, uint64_t deadline_ns)
{
    for (;;) {
        int status = ipc_try_send(endpoint, data, len);
        if (status != IPC_WOULD_BLOCK) {
            return status;
        }
        status = ipc_wait_writable(endpoint, deadline_ns);
        if (status != IPC_OK) {
            return status;
        }
    }
}

int ipc_recv_until(ipc_endpoint *endpoint, void *buffer, uint32_t capacity,
                    uint32_t *len, uint64_t deadline_ns)
{
    for (;;) {
        int status = ipc_try_recv(endpoint, buffer, capacity, len);
        if (status != IPC_WOULD_BLOCK) {
            return status;
        }
        status = ipc_wait_readable(endpoint, deadline_ns);
        if (status != IPC_OK) {
            return status;
        }
    }
}

int ipc_endpoint_get_wait_stats(const ipc_endpoint *endpoint, ipc_wait_stats *out)
{
    if (endpoint == NULL || out == NULL) {
        return IPC_INVALID_ARGUMENT;
    }
    *out = endpoint->wait_stats;
    return IPC_OK;
}

bool ipc_endpoint_take_wait_wake(ipc_endpoint *endpoint)
{
    if (endpoint == NULL) {
        return false;
    }
    const bool value = endpoint->wait_stats.woke_from_futex;
    endpoint->wait_stats.woke_from_futex = false;
    return value;
}
