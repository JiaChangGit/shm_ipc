#include "runtime.h"
#include "selftest.h"

#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>

#define NS_PER_SECOND UINT64_C(1000000000)
#define CONTROL_SLICE_NS UINT64_C(50000000)

typedef struct worker_stats {
    uint64_t count, bytes, first_seq, last_seq;
    uint64_t gaps, dups, corrupt, len_errors;
    uint64_t first_timeout_elapsed_ns, rate_lag;
    uint64_t measure_count, measure_bytes, measure_start, measure_end;
    uint64_t latency_hist[496], latency_hist_after_wait[496], ts_negative;
    uint32_t last_phase;
    bool observed_phase, first_timeout;
} worker_stats;

static uint64_t get_le64(const uint8_t *bytes)
{
    uint64_t value = 0;
    for (uint32_t i = 0; i < 8U; ++i) {
        value |= (uint64_t)bytes[i] << (i * 8U);
    }
    return value;
}

static uint64_t deadline_after(uint64_t now, uint64_t duration)
{
    return duration > UINT64_MAX - now ? UINT64_MAX : now + duration;
}

static void empty_signal_handler(int signal_number)
{
    (void)signal_number;
}

static int install_worker_signals(void)
{
    struct sigaction action;
    memset(&action, 0, sizeof(action));
    sigemptyset(&action.sa_mask);
    action.sa_handler = SIG_IGN;
    if (ipc_sys_sigaction(SIGPIPE, &action, NULL) != 0) {
        return IPC_SYSTEM_ERROR;
    }
    action.sa_handler = empty_signal_handler;
    return ipc_sys_sigaction(SIGUSR1, &action, NULL) == 0 ? IPC_OK : IPC_SYSTEM_ERROR;
}

static int control_alive(void)
{
    struct pollfd event = {.fd = 3, .events = POLLIN | POLLRDHUP, .revents = 0};
    if (ipc_sys_poll(&event, 1, 0) < 0 || (event.revents & POLLNVAL) != 0) {
        return IPC_SYSTEM_ERROR;
    }
    if ((event.revents & (POLLHUP | POLLRDHUP | POLLERR)) != 0) {
        return IPC_PEER_LOST;
    }
    /* START 以後 Controller 不再送 frame；額外資料是協定錯誤。 */
    return (event.revents & POLLIN) != 0 ? IPC_PROTOCOL_ERROR : IPC_OK;
}

static int worker_state(ipc_endpoint *endpoint)
{
    const uint32_t state = atomic_load_explicit(endpoint->state, memory_order_acquire);
    if (state == IPC_STATE_ABORTED) {
        return IPC_SESSION_ABORTED;
    }
    if (endpoint->role == IPC_ROLE_PRODUCER && state != IPC_STATE_RUNNING) {
        return state == IPC_STATE_STOPPING ? IPC_SHUTTING_DOWN : IPC_INVALID_STATE;
    }
    if (endpoint->role == IPC_ROLE_CONSUMER && state != IPC_STATE_RUNNING &&
        state != IPC_STATE_STOPPING && state != IPC_STATE_DRAINING) {
        return IPC_INVALID_STATE;
    }
    return control_alive();
}

/* rate、burst 與測試用 delay 也定期檢查狀態，不把停止延後到整段 sleep 結束。 */
static int sleep_until(ipc_endpoint *endpoint, uint64_t deadline)
{
    for (;;) {
        const int status = worker_state(endpoint);
        const uint64_t now = ipc_now_ns();
        if (status != IPC_OK) {
            return status;
        }
        if (now == 0) {
            return IPC_SYSTEM_ERROR;
        }
        if (now >= deadline) {
            return IPC_OK;
        }
        const uint64_t next = deadline - now > CONTROL_SLICE_NS
            ? now + CONTROL_SLICE_NS : deadline;
        const struct timespec request = {
            .tv_sec = (time_t)(next / NS_PER_SECOND),
            .tv_nsec = (long)(next % NS_PER_SECOND)
        };
        if (ipc_sys_clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &request, NULL) != 0) {
            return IPC_SYSTEM_ERROR;
        }
    }
}

static int sleep_for(ipc_endpoint *endpoint, uint64_t nanoseconds)
{
    const uint64_t now = ipc_now_ns();
    return now == 0 ? IPC_SYSTEM_ERROR : sleep_until(endpoint, deadline_after(now, nanoseconds));
}

static int wait_start(ipc_endpoint *endpoint)
{
    const uint64_t now = ipc_now_ns();
    if (now == 0) {
        return IPC_SYSTEM_ERROR;
    }
    const uint64_t deadline = deadline_after(now, UINT64_C(10000000000));
    for (;;) {
        const uint64_t current = ipc_now_ns();
        if (current == 0) {
            return IPC_SYSTEM_ERROR;
        }
        if (current >= deadline) {
            return IPC_TIMEOUT;
        }
        if (atomic_load_explicit(endpoint->state, memory_order_acquire) == IPC_STATE_ABORTED) {
            return IPC_SESSION_ABORTED;
        }
        const uint64_t remaining_ms = (deadline - current + UINT64_C(999999)) / UINT64_C(1000000);
        struct pollfd event = {.fd = 3, .events = POLLIN | POLLRDHUP, .revents = 0};
        const int timeout = remaining_ms > 50U ? 50 : (int)remaining_ms;
        if (ipc_sys_poll(&event, 1, timeout) < 0 || (event.revents & POLLNVAL) != 0) {
            return IPC_SYSTEM_ERROR;
        }
        if ((event.revents & POLLIN) != 0) {
            ipc_ctrl_frame frame;
            const int received = ipc_ctrl_recv(3, &frame, MSG_DONTWAIT);
            if (received == 0) {
                return IPC_PEER_LOST;
            }
            if (received < 0) {
                return IPC_SYSTEM_ERROR;
            }
            const uint32_t state = atomic_load_explicit(endpoint->state, memory_order_acquire);
            if (state == IPC_STATE_ABORTED) {
                return IPC_SESSION_ABORTED;
            }
            if (frame.type != IPC_CTRL_START || frame.code != 0 || frame.arg != 0 ||
                (state != IPC_STATE_RUNNING && state != IPC_STATE_STOPPING &&
                 !(state == IPC_STATE_DRAINING && endpoint->role == IPC_ROLE_CONSUMER))) {
                return IPC_PROTOCOL_ERROR;
            }
            return IPC_OK;
        }
        if ((event.revents & (POLLHUP | POLLRDHUP | POLLERR)) != 0) {
            return IPC_PEER_LOST;
        }
    }
}

static void configure_crash(ipc_endpoint *endpoint, const ipc_run_options *options)
{
    static const struct { const char *name; ipc_hook_point point; } points[] = {
        {"BEFORE_SLOT_WRITE", IPC_HOOK_BEFORE_SLOT_WRITE},
        {"BEFORE_TAIL_PUBLISH", IPC_HOOK_BEFORE_TAIL_PUBLISH},
        {"AFTER_TAIL_PUBLISH", IPC_HOOK_AFTER_TAIL_PUBLISH},
        {"AFTER_WAKE", IPC_HOOK_AFTER_WAKE},
        {"BEFORE_WAIT", IPC_HOOK_BEFORE_WAIT},
        {"BEFORE_SLOT_READ", IPC_HOOK_BEFORE_SLOT_READ},
        {"BEFORE_HEAD_RELEASE", IPC_HOOK_BEFORE_HEAD_RELEASE},
        {"AFTER_HEAD_RELEASE", IPC_HOOK_AFTER_HEAD_RELEASE}
    };
    if (!options->crash_enabled || options->session_index != 0U ||
        options->crash_role != options->role) {
        return;
    }
    for (size_t i = 0; i < sizeof(points) / sizeof(points[0]); ++i) {
        if (strcmp(options->crash_point, points[i].name) == 0) {
            endpoint->crash_enabled = true;
            endpoint->crash_point = points[i].point;
            endpoint->crash_n = options->crash_n;
            return;
        }
    }
}

static void record_timeout(worker_stats *stats, uint64_t started)
{
    if (!stats->first_timeout) {
        const uint64_t now = ipc_now_ns();
        stats->first_timeout = true;
        stats->first_timeout_elapsed_ns = now >= started ? now - started : 0;
    }
}

static int wait_queue(ipc_endpoint *endpoint, bool readable,
                      const ipc_run_options *options, worker_stats *stats)
{
    for (;;) {
        const uint64_t started = ipc_now_ns();
        if (started == 0) {
            return IPC_SYSTEM_ERROR;
        }
        const uint64_t deadline = deadline_after(started, options->op_timeout_ns);
        const int status = readable ? ipc_wait_readable(endpoint, deadline)
                                    : ipc_wait_writable(endpoint, deadline);
        if (status != IPC_TIMEOUT) {
            return status;
        }
        record_timeout(stats, started);
    }
}

static void record_measure(ipc_endpoint *endpoint, worker_stats *stats, uint32_t length,
                            bool *measured)
{
    const ipc_header *header = endpoint->region.base;
    const uint32_t phase = atomic_load_explicit(&header->bench_phase, memory_order_relaxed);
    if (!stats->observed_phase || phase != stats->last_phase) {
        const uint64_t changed_at = ipc_now_ns();
        if (phase == 1U) {
            stats->measure_start = changed_at;
        } else if (stats->observed_phase && stats->last_phase == 1U) {
            stats->measure_end = changed_at;
        }
        stats->observed_phase = true;
        stats->last_phase = phase;
    }
    *measured = phase == 1U;
    if (*measured) {
        ++stats->measure_count;
        stats->measure_bytes += length;
    }
}

static void record_message(worker_stats *stats, uint64_t sequence, uint32_t length)
{
    if (stats->count == 0) {
        stats->first_seq = sequence;
    }
    stats->last_seq = sequence;
    ++stats->count;
    stats->bytes += length;
}

static int produce(ipc_endpoint *endpoint, const ipc_run_options *options, worker_stats *stats)
{
    uint8_t private_buffer[IPC_PAYLOAD_MAX];
    (void)ipc_pattern_fill(private_buffer, options->seed, options->config.initial_position,
                           options->config.max_payload, false);
    const uint64_t rate_start = ipc_now_ns();
    uint64_t last_control = 0;
    if (rate_start == 0) {
        return IPC_SYSTEM_ERROR;
    }
    while (options->duration_mode || stats->count < options->messages) {
        /* tail 的下一個值也必須可表示；本專案不支援 u64 position 繞回。 */
        if (stats->count >= UINT64_MAX - options->config.initial_position) {
            return IPC_PROTOCOL_ERROR;
        }
        const uint64_t now = ipc_now_ns();
        if (now == 0) {
            return IPC_SYSTEM_ERROR;
        }
        if (now - last_control >= CONTROL_SLICE_NS) {
            const int alive = worker_state(endpoint);
            last_control = now;
            if (alive != IPC_OK) {
                return alive;
            }
        }
        if (options->rate != 0) {
            const long double offset = (long double)stats->count * (long double)NS_PER_SECOND
                / (long double)options->rate;
            if (offset > (long double)(UINT64_MAX - rate_start)) {
                return IPC_INVALID_ARGUMENT;
            }
            const uint64_t scheduled = rate_start + (uint64_t)offset;
            if (now > scheduled && stats->count != 0) {
                ++stats->rate_lag;
            } else {
                const int status = sleep_until(endpoint, scheduled);
                if (status != IPC_OK) {
                    return status;
                }
            }
        }
        const uint64_t sequence = options->config.initial_position + stats->count;
        const uint32_t length = ipc_pattern_length(options->seed, sequence,
                                                   options->config.max_payload, options->varlen);
        int status;
        if (!options->lease && options->batch == 1U && !options->latency) {
            if (!options->perf) {
                (void)ipc_pattern_fill(private_buffer, options->seed, sequence,
                                       options->config.max_payload, options->varlen);
            } else {
                ipc_put_le64(private_buffer, sequence);
            }
            for (;;) {
                const uint64_t started = ipc_now_ns();
                if (started == 0) {
                    return IPC_SYSTEM_ERROR;
                }
                status = ipc_send_until(endpoint, private_buffer, length,
                                         deadline_after(started, options->op_timeout_ns));
                if (status != IPC_TIMEOUT) {
                    break;
                }
                record_timeout(stats, started);
            }
        } else {
            uint8_t *payload = NULL;
            for (;;) {
                status = ipc_send_claim(endpoint, &payload);
                if (status != IPC_WOULD_BLOCK) {
                    break;
                }
                status = wait_queue(endpoint, false, options, stats);
                if (status != IPC_OK) {
                    return status;
                }
            }
            if (status == IPC_OK) {
                if (options->lease && !options->perf) {
                    (void)ipc_pattern_fill(payload, options->seed, sequence,
                                           options->config.max_payload, options->varlen);
                } else {
                    if (!options->perf) {
                        (void)ipc_pattern_fill(private_buffer, options->seed, sequence,
                                               options->config.max_payload, options->varlen);
                    } else {
                        ipc_put_le64(private_buffer, sequence);
                    }
                    memcpy(payload, private_buffer, length);
                }
                if (options->latency) {
                    const uint64_t timestamp = ipc_now_ns();
                    if (timestamp == 0) {
                        ipc_send_cancel(endpoint);
                        return IPC_SYSTEM_ERROR;
                    }
                    ipc_put_le64(payload + 8U, timestamp);
                }
                status = ipc_send_stage(endpoint, length);
                if (status == IPC_OK && endpoint->staged >= options->batch) {
                    status = ipc_send_flush(endpoint);
                }
            }
        }
        if (status != IPC_OK) {
            return status;
        }
        record_message(stats, sequence, length);
        bool measured;
        record_measure(endpoint, stats, length, &measured);
        if (options->producer_delay_us != 0 &&
            stats->count % options->producer_delay_every == 0) {
            status = sleep_for(endpoint, options->producer_delay_us * UINT64_C(1000));
            if (status != IPC_OK) {
                return status;
            }
        }
        if (options->burst != 0 && stats->count % options->burst == 0) {
            status = sleep_for(endpoint, options->burst_gap_us * UINT64_C(1000));
            if (status != IPC_OK) {
                return status;
            }
        }
    }
    return IPC_OK;
}

static int verify_payload(const ipc_run_options *options, worker_stats *stats,
                           const uint8_t *payload, uint32_t length, uint64_t *sequence)
{
    const uint64_t expected = options->config.initial_position + stats->count;
    if (length < 16U) {
        ++stats->len_errors;
        return IPC_PROTOCOL_ERROR;
    }
    *sequence = get_le64(payload);
    if (*sequence > expected) {
        ++stats->gaps;
    } else if (*sequence < expected) {
        ++stats->dups;
    }
    const uint32_t expected_length = ipc_pattern_length(options->seed, expected,
                                                         options->config.max_payload, options->varlen);
    if (length != expected_length) {
        ++stats->len_errors;
    }
    if (!options->perf && length == expected_length) {
        uint8_t expected_payload[IPC_PAYLOAD_MAX];
        (void)ipc_pattern_fill(expected_payload, options->seed, expected,
                               options->config.max_payload, options->varlen);
        if ((!options->latency && memcmp(payload, expected_payload, length) != 0) ||
            (options->latency && (memcmp(payload, expected_payload, 8U) != 0 ||
             memcmp(payload + 16U, expected_payload + 16U, length - 16U) != 0))) {
            ++stats->corrupt;
        }
    }
    return stats->gaps != 0 || stats->dups != 0 || stats->corrupt != 0 || stats->len_errors != 0
        ? IPC_PROTOCOL_ERROR : IPC_OK;
}

static int consume(ipc_endpoint *endpoint, const ipc_run_options *options, worker_stats *stats)
{
    uint8_t private_buffer[IPC_PAYLOAD_MAX];
    uint64_t last_control = 0;
    for (;;) {
        const uint64_t now = ipc_now_ns();
        if (now == 0) {
            return IPC_SYSTEM_ERROR;
        }
        if (now - last_control >= CONTROL_SLICE_NS) {
            const int alive = worker_state(endpoint);
            last_control = now;
            if (alive != IPC_OK) {
                return alive;
            }
        }
        uint32_t length = 0;
        uint64_t observed_time = 0;
        const uint8_t *payload = private_buffer;
        bool peeked = false;
        int status;
        if (!options->lease && options->batch == 1U && !options->latency) {
            for (;;) {
                const uint64_t started = ipc_now_ns();
                if (started == 0) {
                    return IPC_SYSTEM_ERROR;
                }
                status = ipc_recv_until(endpoint, private_buffer, IPC_PAYLOAD_MAX, &length,
                                         deadline_after(started, options->op_timeout_ns));
                if (status != IPC_TIMEOUT) {
                    break;
                }
                record_timeout(stats, started);
            }
        } else {
            for (;;) {
                status = ipc_recv_peek(endpoint, &payload, &length);
                if (status != IPC_WOULD_BLOCK) {
                    break;
                }
                status = wait_queue(endpoint, true, options, stats);
                if (status != IPC_OK) {
                    return status;
                }
            }
            if (status == IPC_OK) {
                peeked = true;
                if (options->latency) {
                    observed_time = ipc_now_ns();
                    if (observed_time == 0) {
                        ipc_recv_unpeek(endpoint);
                        return IPC_SYSTEM_ERROR;
                    }
                }
                if (!options->lease || !options->perf) {
                    /* 正確性驗證只看私有副本；長度沿用 peek 驗證過的區域值。 */
                    memcpy(private_buffer, payload, length);
                    payload = private_buffer;
                }
            }
        }
        if (status != IPC_OK) {
            return status;
        }
        const bool after_wait = ipc_endpoint_take_wait_wake(endpoint);
        uint64_t sequence = 0;
        status = verify_payload(options, stats, payload, length, &sequence);
        bool measured = false;
        if (status == IPC_OK) {
            record_measure(endpoint, stats, length, &measured);
            if (options->latency && measured) {
                const uint64_t timestamp = get_le64(payload + 8U);
                const uint64_t latency = observed_time >= timestamp ? observed_time - timestamp : 0;
                if (observed_time < timestamp) {
                    ++stats->ts_negative;
                }
                const uint32_t bucket = ipc_histogram_index(latency);
                ++stats->latency_hist[bucket];
                if (after_wait) {
                    ++stats->latency_hist_after_wait[bucket];
                }
            }
            record_message(stats, sequence, length);
        }
        if (peeked) {
            if (status == IPC_OK) {
                status = ipc_recv_defer(endpoint);
                if (status == IPC_OK && endpoint->deferred >= options->batch) {
                    status = ipc_recv_flush(endpoint);
                }
            } else {
                ipc_recv_unpeek(endpoint);
            }
        }
        if (status != IPC_OK) {
            return status;
        }
        if (options->consumer_delay_us != 0 &&
            stats->count % options->consumer_delay_every == 0) {
            status = sleep_for(endpoint, options->consumer_delay_us * UINT64_C(1000));
            if (status != IPC_OK) {
                return status;
            }
        }
    }
}

static void write_histogram(FILE *stream, const uint64_t histogram[496])
{
    bool first = true;
    fputc('[', stream);
    for (uint32_t i = 0; i < 496U; ++i) {
        if (histogram[i] != 0) {
            fprintf(stream, "%s[%" PRIu32 ",%" PRIu64 "]", first ? "" : ",", i, histogram[i]);
            first = false;
        }
    }
    fputc(']', stream);
}

static int write_stats(const ipc_run_options *options, ipc_endpoint *endpoint,
                       worker_stats *stats, const char *status_name)
{
    const char *role = options->role == IPC_RUN_PRODUCER ? "producer" : "consumer";
    const size_t path_size = strlen(options->out_dir) + 64U;
    char *path = malloc(path_size);
    if (path == NULL) {
        return IPC_SYSTEM_ERROR;
    }
    (void)snprintf(path, path_size, "%s/%s.s%" PRIu32 ".json", options->out_dir, role,
                   options->session_index);
    FILE *stream = fopen(path, "w");
    free(path);
    if (stream == NULL) {
        return IPC_SYSTEM_ERROR;
    }
    ipc_wait_stats wait_stats = {0};
    if (endpoint != NULL) {
        (void)ipc_endpoint_get_wait_stats(endpoint, &wait_stats);
    }
    if (stats->measure_start != 0 && stats->measure_end == 0) {
        stats->measure_end = ipc_now_ns();
    }
    fprintf(stream, "{\"engine\":\"c\",\"role\":\"%s\",\"status\":", role);
    ipc_json_string(stream, status_name);
    fprintf(stream,
        ",\"count\":%" PRIu64 ",\"bytes\":%" PRIu64
        ",\"first_seq\":%" PRIu64 ",\"last_seq\":%" PRIu64
        ",\"would_block\":%" PRIu64 ",\"spins\":%" PRIu64
        ",\"spin_limit_final\":%" PRIu32 ",\"flushes\":%" PRIu64
        ",\"futex_waits\":%" PRIu64 ",\"futex_wakes\":%" PRIu64
        ",\"futex_eagain\":%" PRIu64 ",\"futex_eintr\":%" PRIu64
        ",\"slice_timeouts\":%" PRIu64 ",\"late_ready\":%" PRIu64
        ",\"sys_calls\":%" PRIu64 ",\"op_timeouts\":%" PRIu64
        ",\"first_timeout_elapsed_ms\":%.6f,\"rate_lag\":%" PRIu64
        ",\"verify\":{\"gaps\":%" PRIu64 ",\"dups\":%" PRIu64
        ",\"corrupt\":%" PRIu64 ",\"len_errors\":%" PRIu64 "}"
        ",\"measure\":{\"count\":%" PRIu64 ",\"bytes\":%" PRIu64
        ",\"t_start_ns\":%" PRIu64 ",\"t_end_ns\":%" PRIu64 "},\"latency_hist\":",
        stats->count, stats->bytes, stats->first_seq, stats->last_seq,
        endpoint != NULL ? endpoint->would_block : 0, wait_stats.spins,
        wait_stats.spin_limit_final, wait_stats.flushes, wait_stats.futex_waits,
        wait_stats.futex_wakes, wait_stats.futex_eagain, wait_stats.futex_eintr,
        wait_stats.slice_timeouts, wait_stats.late_ready, ipc_sys_count(), wait_stats.op_timeouts,
        (double)stats->first_timeout_elapsed_ns / 1000000.0, stats->rate_lag,
        stats->gaps, stats->dups, stats->corrupt, stats->len_errors,
        stats->measure_count, stats->measure_bytes, stats->measure_start, stats->measure_end);
    write_histogram(stream, stats->latency_hist);
    fputs(",\"latency_hist_after_wait\":", stream);
    write_histogram(stream, stats->latency_hist_after_wait);
    fprintf(stream, ",\"ts_negative\":%" PRIu64 "}\n", stats->ts_negative);
    const bool failed = ferror(stream) != 0;
    const int closed = fclose(stream);
    return !failed && closed == 0 ? IPC_OK : IPC_SYSTEM_ERROR;
}

int ipc_worker_run(const ipc_run_options *options)
{
    ipc_endpoint *endpoint = NULL;
    worker_stats stats = {0};
    int status = IPC_SYSTEM_ERROR;
    int result = 4;
    int socket_type = 0;
    bool ready = false;
    bool normal = false;
    bool owns_memfd = true;
    if (options->session_index == 0 && options->syscall_crash_enabled &&
        options->syscall_crash_role == options->role) {
        ipc_sys_set_crash(options->syscall_crash_n);
    }
    /* 先設定 parent-death signal，再檢查父程序，封住設定前父程序死亡的空窗。 */
    if (ipc_sys_prctl_pdeathsig(SIGKILL) != 0 || ipc_sys_getppid() != options->parent_pid ||
        install_worker_signals() != IPC_OK ||
        ipc_sys_socket_type(3, &socket_type) != 0 || socket_type != SOCK_SEQPACKET) {
        goto cleanup;
    }
    const int cpu = options->role == IPC_RUN_PRODUCER ? options->cpu_producer : options->cpu_consumer;
    if (cpu >= 0) {
        cpu_set_t set;
        CPU_ZERO(&set);
        CPU_SET((size_t)cpu, &set);
        if (ipc_sys_sched_setaffinity(0, sizeof(set), &set) != 0) {
            goto cleanup;
        }
    }
    ipc_wait_opts wait = options->wait;
    wait.control_fd = 3;
    wait.pre_wait_sleep_ms = options->role == IPC_RUN_PRODUCER
        ? options->producer_pre_wait_ms : options->consumer_pre_wait_ms;
    if (options->session_index != 0U) {
        wait.chaos_enabled = false;
        wait.pre_wait_sleep_ms = 0;
    }
    status = ipc_endpoint_open_fd(4, options->generation,
        options->role == IPC_RUN_PRODUCER ? IPC_ROLE_PRODUCER : IPC_ROLE_CONSUMER, &wait, &endpoint);
    if (status != IPC_OK) {
        goto cleanup;
    }
    const ipc_config *attached = &endpoint->region.config;
    if (attached->capacity != options->config.capacity ||
        attached->max_payload != options->config.max_payload ||
        attached->notify_mode != options->config.notify_mode ||
        attached->initial_position != options->config.initial_position ||
        attached->flags != options->config.flags) {
        /* payload 寫入長度依 CLI 決定，必須先和 attach 的私有快照一致。 */
        status = IPC_ABI_MISMATCH;
        goto cleanup;
    }
    owns_memfd = false;
    if (ipc_sys_close(4) != 0) {
        status = IPC_SYSTEM_ERROR;
        goto cleanup;
    }
    configure_crash(endpoint, options);
    if (ipc_ctrl_send(3, IPC_CTRL_ATTACHED, 0, 0) != 0) {
        status = IPC_PEER_LOST;
        goto cleanup;
    }
    status = wait_start(endpoint);
    if (status != IPC_OK) {
        goto cleanup;
    }
    ready = true;
    const uint64_t start_delay_ms = options->session_index != 0U ? 0 :
        (options->role == IPC_RUN_PRODUCER ? options->producer_start_delay_ms
                                          : options->consumer_start_delay_ms);
    if (start_delay_ms != 0) {
        status = sleep_for(endpoint, start_delay_ms * UINT64_C(1000000));
        if (status != IPC_OK) {
            goto data_end;
        }
    }
    status = options->role == IPC_RUN_PRODUCER ? produce(endpoint, options, &stats)
                                              : consume(endpoint, options, &stats);
data_end:
    normal = options->role == IPC_RUN_PRODUCER
        ? status == IPC_OK || status == IPC_SHUTTING_DOWN : status == IPC_END_OF_STREAM;
    if (normal) {
        status = options->role == IPC_RUN_PRODUCER ? ipc_send_flush(endpoint) : ipc_recv_flush(endpoint);
        normal = status == IPC_OK;
    }
cleanup:
    if (normal) {
        status = write_stats(options, endpoint, &stats, "OK");
        if (status == IPC_OK && ipc_ctrl_send(3,
            options->role == IPC_RUN_PRODUCER ? IPC_CTRL_PRODUCER_DONE : IPC_CTRL_CONSUMER_DONE,
            0, stats.count) == 0) {
            result = 0;
        } else {
            status = IPC_SYSTEM_ERROR;
            (void)write_stats(options, endpoint, &stats, ipc_status_name(status));
        }
    } else {
        if (status == IPC_PROTOCOL_ERROR && ready) {
            result = 3;
        } else if (status == IPC_SESSION_ABORTED || status == IPC_PEER_LOST) {
            result = 2;
        }
        (void)write_stats(options, endpoint, &stats, ipc_status_name(status));
    }
    if (result != 0 && result != 2) {
        (void)ipc_ctrl_send(3, IPC_CTRL_FATAL, (uint32_t)status, stats.count);
        fprintf(stderr, "ERROR worker %s: %s%s\n",
            options->role == IPC_RUN_PRODUCER ? "producer" : "consumer", ipc_status_name(status),
            ready ? "" : " during startup");
    }
    ipc_endpoint_close(endpoint);
    if (owns_memfd) {
        (void)ipc_sys_close(4);
    }
    (void)ipc_sys_close(3);
    return result;
}
