#include "ipc.h"
#include "ipc_sys.h"
#include "internal.h"

#include <inttypes.h>
#include <pthread.h>
#include <stdio.h>

typedef struct state_wait_task {
    ipc_endpoint *endpoint;
    uint64_t deadline;
    bool readable;
    int wait_status;
    int operation_status;
} state_wait_task;

static uint64_t monotonic_ns(void)
{
    struct timespec now;
    if (ipc_sys_clock_gettime(CLOCK_MONOTONIC, &now) != 0) {
        return 0;
    }
    return (uint64_t)now.tv_sec * UINT64_C(1000000000) + (uint64_t)now.tv_nsec;
}

static void *wait_for_state(void *argument)
{
    state_wait_task *task = argument;
    task->wait_status = task->readable
        ? ipc_wait_readable(task->endpoint, task->deadline)
        : ipc_wait_writable(task->endpoint, task->deadline);
    if (task->wait_status == IPC_OK) {
        if (task->readable) {
            const uint8_t *payload = NULL;
            uint32_t length = 0;
            task->operation_status = ipc_recv_peek(task->endpoint, &payload, &length);
            if (task->operation_status == IPC_OK) {
                ipc_recv_unpeek(task->endpoint);
            }
        } else {
            uint8_t *payload = NULL;
            task->operation_status = ipc_send_claim(task->endpoint, &payload);
            if (task->operation_status == IPC_OK) {
                ipc_send_cancel(task->endpoint);
            }
        }
    }
    return NULL;
}

#define CHECK(condition) do { if (!(condition)) { \
    fprintf(stderr, "FAIL state_wait:%d: %s\n", __LINE__, #condition); \
    failed = 1; goto cleanup; } } while (0)

static const char *state_name(uint32_t state)
{
    if (state == IPC_STATE_DRAINING) { return "DRAINING"; }
    if (state == IPC_STATE_STOPPING) { return "STOPPING"; }
    return "ABORTED";
}

static int check_transition(bool readable, uint32_t state, int expected_operation)
{
    const ipc_config config = {2, 64, IPC_NOTIFY_COND, 0, 0};
    const ipc_wait_opts opts = {.wait_slice_ms = 5000, .control_fd = -1};
    ipc_session *session = NULL;
    ipc_endpoint *producer = NULL;
    ipc_endpoint *consumer = NULL;
    ipc_header *header = NULL;
    uint8_t generation[16];
    pthread_t thread;
    bool started = false;
    int failed = 0;
    ipc_wait_stats stats;
    state_wait_task task = {.readable = readable, .wait_status = IPC_SYSTEM_ERROR,
                            .operation_status = IPC_SYSTEM_ERROR};

    CHECK(ipc_session_create(&config, &session) == IPC_OK);
    CHECK(ipc_session_get_generation(session, generation) == IPC_OK);
    const int fd = ipc_session_memfd(session);
    CHECK(fd >= 0);
    CHECK(ipc_endpoint_open_fd(fd, generation, IPC_ROLE_PRODUCER, &opts, &producer) == IPC_OK);
    CHECK(ipc_endpoint_open_fd(fd, generation, IPC_ROLE_CONSUMER, &opts, &consumer) == IPC_OK);
    header = session->base;
    ipc_session_set_state(session, IPC_STATE_RUNNING);
    if (!readable) {
        for (uint64_t value = 0; value < config.capacity; ++value) {
            CHECK(ipc_try_send(producer, &value, sizeof(value)) == IPC_OK);
        }
    }

    const uint32_t ne_before = atomic_load_explicit(&header->not_empty_epoch, memory_order_acquire);
    const uint32_t nf_before = atomic_load_explicit(&header->not_full_epoch, memory_order_acquire);
    _Atomic uint32_t *registered = readable ? &header->not_empty_waiters
                                           : &header->not_full_waiters;
    task.endpoint = readable ? consumer : producer;
    const uint64_t start = monotonic_ns();
    CHECK(start != 0);
    task.deadline = start + UINT64_C(2000000000);
    CHECK(pthread_create(&thread, NULL, wait_for_state, &task) == 0);
    started = true;

    /* 登記為等待者後才改 state，不用 sleep 猜另一條執行緒走到哪裡。
     * 改 state 仍可能落在 recheck 或 futex 前；這兩條路徑都必須正確返回。 */
    while (atomic_load_explicit(registered, memory_order_acquire) != 1U) {
        const uint64_t now = monotonic_ns();
        CHECK(now != 0 && now < task.deadline);
        (void)ipc_sys_sched_yield();
    }
    ipc_session_set_state(session, state);
    CHECK(pthread_join(thread, NULL) == 0);
    started = false;
    CHECK(task.wait_status == IPC_OK);
    CHECK(task.operation_status == expected_operation);
    CHECK(atomic_load_explicit(&header->lifecycle_state, memory_order_acquire) == state);
    CHECK(atomic_load_explicit(&header->not_empty_epoch, memory_order_acquire) == ne_before + 1U);
    CHECK(atomic_load_explicit(&header->not_full_epoch, memory_order_acquire) == nf_before + 1U);
    CHECK(atomic_load_explicit(&header->not_empty_waiters, memory_order_acquire) == 0U);
    CHECK(atomic_load_explicit(&header->not_full_waiters, memory_order_acquire) == 0U);
    CHECK(ipc_endpoint_get_wait_stats(task.endpoint, &stats) == IPC_OK);
    CHECK(stats.slice_timeouts == 0 && stats.late_ready == 0 && stats.op_timeouts == 0);
    printf("PASS state_wait role=%s state=%s wait=%d operation=%d futex_waits=%" PRIu64
           " eagain=%" PRIu64 " both_epochs_advanced=1\n",
           readable ? "consumer" : "producer", state_name(state), task.wait_status,
           task.operation_status, stats.futex_waits, stats.futex_eagain);

cleanup:
    /* 先讓等待者可退出，join 後才釋放 endpoint 與 session mapping。 */
    if (started) {
        ipc_session_set_state(session, IPC_STATE_ABORTED);
        (void)pthread_join(thread, NULL);
    }
    ipc_endpoint_close(consumer);
    ipc_endpoint_close(producer);
    ipc_session_destroy(session);
    return failed;
}

int main(void)
{
    if (check_transition(true, IPC_STATE_DRAINING, IPC_END_OF_STREAM) != 0 ||
        check_transition(true, IPC_STATE_ABORTED, IPC_SESSION_ABORTED) != 0 ||
        check_transition(false, IPC_STATE_STOPPING, IPC_SHUTTING_DOWN) != 0 ||
        check_transition(false, IPC_STATE_ABORTED, IPC_SESSION_ABORTED) != 0) {
        return 1;
    }
    return 0;
}
