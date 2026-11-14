#include "ipc.h"
#include "ipc_sys.h"
#include "internal.h"

#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <string.h>

typedef struct edge_fixture {
    void *memory;
    size_t size;
    ipc_endpoint *consumer;
} edge_fixture;

static uint64_t now_ns(void)
{
    struct timespec now;
    if (ipc_sys_clock_gettime(CLOCK_MONOTONIC, &now) != 0) {
        return 0;
    }
    return (uint64_t)now.tv_sec * UINT64_C(1000000000) + (uint64_t)now.tv_nsec;
}

static void close_fixture(edge_fixture *fixture)
{
    ipc_endpoint_close(fixture->consumer);
    free(fixture->memory);
    memset(fixture, 0, sizeof(*fixture));
}

static int open_fixture(edge_fixture *fixture, const ipc_wait_opts *opts)
{
    const ipc_config config = {2, 64, IPC_NOTIFY_COND, 0, 0};
    const uint8_t generation[16] = {3, 4, 5};
    uint32_t stride = 0;
    if (ipc_layout_size(&config, &stride, &fixture->size) != IPC_OK) {
        return 1;
    }
    fixture->memory = aligned_alloc(64, fixture->size);
    if (fixture->memory == NULL ||
        ipc_region_initialize(fixture->memory, fixture->size, &config, generation) != IPC_OK ||
        ipc_endpoint_open_mem(fixture->memory, fixture->size, generation,
                              IPC_ROLE_CONSUMER, opts, &fixture->consumer) != IPC_OK) {
        return 1;
    }
    atomic_store_explicit(&((ipc_header *)fixture->memory)->lifecycle_state,
                          IPC_STATE_RUNNING, memory_order_release);
    return 0;
}

#define CHECK(condition) do { if (!(condition)) { \
    fprintf(stderr, "FAIL %s:%d: %s\n", __func__, __LINE__, #condition); \
    failed = 1; goto cleanup; } } while (0)

typedef struct close_task {
    int fd;
    uint64_t at;
    int error;
} close_task;

static void *close_peer(void *argument)
{
    close_task *task = argument;
    const struct timespec scheduled = {(time_t)(task->at / UINT64_C(1000000000)),
                                       (long)(task->at % UINT64_C(1000000000))};
    task->error = ipc_sys_clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &scheduled, NULL);
    if (ipc_sys_close(task->fd) != 0) { task->error = 1; }
    return NULL;
}

static int control_edges(void)
{
    edge_fixture fixture = {0};
    int channels[2] = {-1, -1};
    int failed = 0;
    char received = '\0';
    ipc_wait_stats stats;
    pthread_t closer;
    bool closer_started = false;
    close_task task = {0};
    CHECK(ipc_sys_socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK | SOCK_CLOEXEC,
                             0, channels) == 0);
    const ipc_wait_opts opts = {.wait_slice_ms = 5000, .control_fd = channels[0]};
    CHECK(open_fixture(&fixture, &opts) == 0);
    CHECK(ipc_sys_send(channels[1], "K", 1, MSG_NOSIGNAL) == 1);
    /* 控制 frame 還在通道中，不能把 POLLIN 誤當死亡或讀掉它。 */
    CHECK(ipc_wait_readable(fixture.consumer, now_ns() + UINT64_C(80000000)) == IPC_TIMEOUT);
    CHECK(ipc_sys_recv(channels[0], &received, 1, MSG_DONTWAIT) == 1 && received == 'K');
    /* 零長度的 SEQPACKET 也是一筆 frame，recv 回 0 不足以單獨證明 EOF。 */
    CHECK(ipc_sys_send(channels[1], "", 0, MSG_NOSIGNAL) == 0);
    CHECK(ipc_wait_readable(fixture.consumer, now_ns() + UINT64_C(30000000)) == IPC_TIMEOUT);
    CHECK(ipc_sys_recv(channels[0], &received, 1, MSG_DONTWAIT) == 0);
    const uint64_t start = now_ns();
    task.fd = channels[1];
    task.at = start + UINT64_C(30000000);
    CHECK(pthread_create(&closer, NULL, close_peer, &task) == 0);
    closer_started = true;
    channels[1] = -1; /* peer fd 的唯一清理責任已交給 closer。 */
    CHECK(ipc_wait_readable(fixture.consumer, start + UINT64_C(500000000)) == IPC_PEER_LOST);
    CHECK(now_ns() - start < UINT64_C(150000000));
    CHECK(pthread_join(closer, NULL) == 0);
    closer_started = false;
    CHECK(task.error == 0);
    CHECK(ipc_endpoint_get_wait_stats(fixture.consumer, &stats) == IPC_OK);
    CHECK(atomic_load_explicit(&((ipc_header *)fixture.memory)->not_empty_waiters,
                               memory_order_acquire) == 0);
    printf("PASS control frames preserved; async EOF reported within the control-check interval\n");
cleanup:
    if (closer_started) { (void)pthread_join(closer, NULL); }
    close_fixture(&fixture);
    if (channels[0] >= 0) { (void)ipc_sys_close(channels[0]); }
    if (channels[1] >= 0) { (void)ipc_sys_close(channels[1]); }
    return failed;
}

static volatile sig_atomic_t signal_hits = 0;

static void handle_signal(int number)
{
    (void)number;
    signal_hits = signal_hits + 1;
}

typedef struct interrupt_task {
    pthread_t target;
    uint64_t start;
    int error;
} interrupt_task;

static void *send_interrupts(void *argument)
{
    interrupt_task *task = argument;
    for (uint64_t i = 1; i <= 11U; ++i) {
        const uint64_t scheduled = task->start + i * UINT64_C(30000000);
        const struct timespec deadline = {(time_t)(scheduled / UINT64_C(1000000000)),
                                          (long)(scheduled % UINT64_C(1000000000))};
        if (ipc_sys_clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &deadline, NULL) != 0 ||
            pthread_kill(task->target, SIGUSR1) != 0) {
            task->error = 1;
            break;
        }
    }
    return NULL;
}

static int interrupt_deadline(void)
{
    edge_fixture fixture = {0};
    const ipc_wait_opts opts = {.wait_slice_ms = 50, .control_fd = -1};
    struct sigaction action;
    struct sigaction previous;
    pthread_t sender;
    bool installed = false;
    bool started = false;
    int failed = 0;
    ipc_wait_stats stats;
    interrupt_task task = {.target = pthread_self()};
    memset(&action, 0, sizeof(action));
    action.sa_handler = handle_signal;
    CHECK(sigemptyset(&action.sa_mask) == 0);
    CHECK(ipc_sys_sigaction(SIGUSR1, &action, &previous) == 0);
    installed = true;
    signal_hits = 0;
    CHECK(open_fixture(&fixture, &opts) == 0);
    task.start = now_ns();
    CHECK(task.start != 0);
    CHECK(pthread_create(&sender, NULL, send_interrupts, &task) == 0);
    started = true;
    CHECK(ipc_wait_readable(fixture.consumer, task.start + UINT64_C(200000000)) == IPC_TIMEOUT);
    const uint64_t elapsed = now_ns() - task.start;
    CHECK(elapsed >= UINT64_C(200000000) && elapsed <= UINT64_C(400000000));
    CHECK(pthread_join(sender, NULL) == 0);
    started = false;
    CHECK(task.error == 0 && signal_hits > 0);
    CHECK(ipc_endpoint_get_wait_stats(fixture.consumer, &stats) == IPC_OK);
    CHECK(stats.futex_eintr > 0);
    CHECK(atomic_load_explicit(&((ipc_header *)fixture.memory)->not_empty_waiters,
                               memory_order_acquire) == 0);
    printf("PASS interrupted wait kept its absolute deadline; EINTR=%llu elapsed_ms=%llu\n",
           (unsigned long long)stats.futex_eintr, (unsigned long long)(elapsed / UINT64_C(1000000)));
cleanup:
    if (started) { (void)pthread_join(sender, NULL); }
    if (installed) { (void)ipc_sys_sigaction(SIGUSR1, &previous, NULL); }
    close_fixture(&fixture);
    return failed;
}

typedef struct wake_task {
    _Atomic uint32_t *word;
    uint64_t deadline;
    int woken;
} wake_task;

static void *wake_without_data(void *argument)
{
    wake_task *task = argument;
    /* 直到 kernel 確認有一個等待者被叫醒，僅用於製造無資料的喚醒。 */
    do {
        task->woken = ipc_sys_futex_wake(task->word, 1);
        if (task->woken != 0) { break; }
        (void)ipc_sys_sched_yield();
    } while (now_ns() < task->deadline);
    return NULL;
}

static int spurious_wake(void)
{
    edge_fixture fixture = {0};
    const ipc_wait_opts opts = {.wait_slice_ms = 25, .control_fd = -1};
    pthread_t sender;
    bool started = false;
    int failed = 0;
    ipc_wait_stats stats;
    wake_task task = {0};
    CHECK(open_fixture(&fixture, &opts) == 0);
    task.word = &((ipc_header *)fixture.memory)->not_empty_epoch;
    task.deadline = now_ns() + UINT64_C(200000000);
    CHECK(pthread_create(&sender, NULL, wake_without_data, &task) == 0);
    started = true;
    CHECK(ipc_wait_readable(fixture.consumer, task.deadline) == IPC_TIMEOUT);
    CHECK(pthread_join(sender, NULL) == 0);
    started = false;
    CHECK(task.woken == 1);
    CHECK(ipc_endpoint_get_wait_stats(fixture.consumer, &stats) == IPC_OK);
    CHECK(stats.futex_waits > 1 && stats.late_ready == 0);
    CHECK(ipc_endpoint_take_wait_wake(fixture.consumer));
    CHECK(!ipc_endpoint_take_wait_wake(fixture.consumer));
    printf("PASS wake without data rechecked the predicate and timed out\n");
cleanup:
    if (started) { (void)pthread_join(sender, NULL); }
    close_fixture(&fixture);
    return failed;
}

static int chaos_sequence(void)
{
    edge_fixture fixture = {0};
    ipc_wait_opts opts = {.control_fd = -1, .chaos_enabled = true, .chaos_seed = 1};
    static const ipc_hook_point points[] = {
        IPC_HOOK_BEFORE_SLOT_READ, IPC_HOOK_BEFORE_HEAD_RELEASE,
        IPC_HOOK_AFTER_HEAD_RELEASE, IPC_HOOK_AFTER_WAKE,
        IPC_HOOK_BEFORE_WAIT, IPC_HOOK_PRE_WAIT
    };
    int failed = 0;
    CHECK(open_fixture(&fixture, &opts) == 0);
    CHECK(fixture.consumer->chaos_state == UINT64_C(2092789425003139053));
    const uint64_t before = ipc_sys_count();
    for (uint32_t i = 0; i < 128U; ++i) {
        ipc_hook(fixture.consumer, points[i % 6U]);
    }
    /* 依 Python mix 參考：第 66、117 次 hook 分別要求 1382、1175 us。 */
    CHECK(fixture.consumer->chaos_state == UINT64_C(13462145905490453932));
    CHECK(ipc_sys_count() - before == 2U);
    close_fixture(&fixture);
    opts.chaos_enabled = false;
    CHECK(open_fixture(&fixture, &opts) == 0);
    const uint64_t disabled_before = ipc_sys_count();
    for (uint32_t i = 0; i < 128U; ++i) {
        ipc_hook(fixture.consumer, points[i % 6U]);
    }
    CHECK(fixture.consumer->chaos_state == UINT64_C(2092789425003139053));
    CHECK(ipc_sys_count() == disabled_before);
    printf("PASS chaos seed/role sequence; enabled sleep calls=2, disabled calls=0\n");
cleanup:
    close_fixture(&fixture);
    return failed;
}

int main(void)
{
    if (control_edges() != 0 || interrupt_deadline() != 0 || spurious_wake() != 0 ||
        chaos_sequence() != 0) {
        return 1;
    }
    return 0;
}
