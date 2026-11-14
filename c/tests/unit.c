#include "ipc.h"
#include "ipc_sys.h"
#include "internal.h"
#include "selftest.h"

#include <fcntl.h>
#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>

typedef struct fixture {
    void *memory;
    size_t size;
    uint32_t stride;
    ipc_config config;
    ipc_endpoint *producer;
    ipc_endpoint *consumer;
} fixture;

static const uint8_t generation[16] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15};
static uint64_t monotonic_ns(void);

static void fixture_close(fixture *f)
{
    ipc_endpoint_close(f->consumer);
    ipc_endpoint_close(f->producer);
    free(f->memory);
    memset(f, 0, sizeof(*f));
}

static int fixture_attach(fixture *f, uint32_t mode, const ipc_wait_opts *options)
{
    f->config.notify_mode = mode;
    ((ipc_header *)f->memory)->notify_mode = mode;
    if (ipc_endpoint_open_mem(f->memory, f->size, generation, IPC_ROLE_PRODUCER,
                              options, &f->producer) != IPC_OK
        || ipc_endpoint_open_mem(f->memory, f->size, generation, IPC_ROLE_CONSUMER,
                                 options, &f->consumer) != IPC_OK) {
        return 1;
    }
    atomic_store_explicit(&((ipc_header *)f->memory)->lifecycle_state, IPC_STATE_RUNNING,
                          memory_order_release);
    return 0;
}

static int fixture_open(fixture *f, uint32_t capacity, uint64_t initial_position, bool attach)
{
    f->config = (ipc_config){capacity, 64, IPC_NOTIFY_POLL, 0, initial_position};
    if (ipc_layout_size(&f->config, &f->stride, &f->size) != IPC_OK) {
        return 1;
    }
    f->memory = aligned_alloc(64, f->size);
    if (f->memory == NULL
        || ipc_region_initialize(f->memory, f->size, &f->config, generation) != IPC_OK) {
        return 1;
    }
    if (attach) {
        return fixture_attach(f, IPC_NOTIFY_POLL, NULL);
    }
    return 0;
}

static ipc_slot_header *slot_header(fixture *f, uint64_t position)
{
    const size_t index = (size_t)(position & ((uint64_t)f->config.capacity - 1U));
    return (ipc_slot_header *)((uint8_t *)f->memory + IPC_HEADER_SIZE + index * f->stride);
}

#define CHECK(expression) do { \
    if (!(expression)) { \
        fprintf(stderr, "FAIL %s:%d: %s\n", __func__, __LINE__, #expression); \
        failed = 1; \
        goto cleanup; \
    } \
} while (0)

#define STATUS(expression, expected) do { \
    const int actual_status = (expression); \
    if (actual_status != (expected)) { \
        fprintf(stderr, "FAIL %s:%d: %s returned %d, expected %d\n", \
                __func__, __LINE__, #expression, actual_status, (int)(expected)); \
        failed = 1; \
        goto cleanup; \
    } \
} while (0)

static int unit_layout(void)
{
    int failed = 0;
    static const struct { uint32_t payload; uint32_t stride; } sizes[] = {
        {64, 128}, {256, 320}, {4096, 4160}
    };
    CHECK(sizeof(ipc_header) == 4096U);
    CHECK(_Alignof(ipc_header) >= 64U);
    CHECK(sizeof(ipc_slot_header) == 16U);
    CHECK(offsetof(ipc_slot_header, sequence) == 0U);
    CHECK(offsetof(ipc_slot_header, length) == 8U);
    CHECK(offsetof(ipc_slot_header, reserved) == 12U);
    CHECK(offsetof(ipc_header, generation) == 0x10U);
    CHECK(offsetof(ipc_header, capacity) == 0x20U);
    CHECK(offsetof(ipc_header, total_bytes) == 0x30U);
    CHECK(offsetof(ipc_header, lifecycle_state) == 0x80U);
    CHECK(offsetof(ipc_header, head) == 0x100U);
    CHECK(offsetof(ipc_header, tail) == 0x180U);
    CHECK(offsetof(ipc_header, not_empty_epoch) == 0x200U);
    CHECK(offsetof(ipc_header, not_empty_waiters) == 0x240U);
    CHECK(offsetof(ipc_header, not_full_epoch) == 0x280U);
    CHECK(offsetof(ipc_header, not_full_waiters) == 0x2c0U);
    CHECK(offsetof(ipc_header, producer_attached) == 0x300U);
    CHECK(offsetof(ipc_header, consumer_attached) == 0x340U);
    for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); ++i) {
        ipc_config config = {4, sizes[i].payload, IPC_NOTIFY_POLL, 0, 0};
        uint32_t stride = 0;
        size_t size = 0;
        STATUS(ipc_layout_size(&config, &stride, &size), IPC_OK);
        CHECK(stride == sizes[i].stride);
        CHECK(size == 4096U + (size_t)4U * sizes[i].stride);
    }
    /* 時鐘讀取不納入注入序號；失敗的 syscall 仍是一次嘗試。 */
    {
        struct timespec now;
        ipc_sys_reset_count();
        CHECK(ipc_sys_clock_gettime(CLOCK_MONOTONIC, &now) == 0);
        CHECK(ipc_sys_count() == 0);
        CHECK(ipc_sys_fcntl(-1, F_GETFD, 0) == -1);
        CHECK(ipc_sys_count() == 1);
    }
cleanup:
    return failed;
}

static int unit_attach(void)
{
    int failed = 0;
    fixture f = {0};
    ipc_endpoint *endpoint = NULL;
    uint8_t *saved = NULL;
    ipc_session *session = NULL;
    int unsealed_fd = -1;
    CHECK(fixture_open(&f, 4, 0, false) == 0);
    saved = malloc(f.size);
    CHECK(saved != NULL);
    memcpy(saved, f.memory, f.size);
    static const struct { size_t offset; uint64_t value; size_t width; } invalid[] = {
        {0x00, 0, 8}, {0x08, 2, 4}, {0x0c, 1, 4}, {0x10, UINT64_MAX, 8},
        {0x20, 0, 4}, {0x20, 3, 4}, {0x20, 131072, 4},
        {0x24, 63, 4}, {0x24, 4097, 4}, {0x28, 64, 4},
        {0x30, 4096, 8}, {0x2c, 1, 4}, {0x38, 3, 4}
    };
    for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i) {
        memcpy(f.memory, saved, f.size);
        memcpy((uint8_t *)f.memory + invalid[i].offset, &invalid[i].value, invalid[i].width);
        STATUS(ipc_endpoint_open_mem(f.memory, f.size, generation, IPC_ROLE_PRODUCER,
                                     NULL, &endpoint), IPC_ABI_MISMATCH);
        CHECK(endpoint == NULL);
    }
    memcpy(f.memory, saved, f.size);
    for (uint32_t state = IPC_STATE_INIT; state <= IPC_STATE_ABORTED; ++state) {
        if (state == IPC_STATE_READY) {
            continue;
        }
        atomic_store_explicit(&((ipc_header *)f.memory)->lifecycle_state, state, memory_order_relaxed);
        STATUS(ipc_endpoint_open_mem(f.memory, f.size, generation, IPC_ROLE_PRODUCER,
                                     NULL, &endpoint), IPC_INVALID_STATE);
        CHECK(endpoint == NULL);
    }
    /* 短來源不可先解讀 header；在 ASan 下也會驗證這條拒絕路徑。 */
    {
        void *tiny = aligned_alloc(64, 64);
        CHECK(tiny != NULL);
        const int status = ipc_endpoint_open_mem(tiny, 64, generation, IPC_ROLE_PRODUCER,
                                                 NULL, &endpoint);
        free(tiny);
        CHECK(status == IPC_ABI_MISMATCH && endpoint == NULL);
    }
    unsealed_fd = ipc_sys_memfd_create("ipc-unit-unsealed", MFD_CLOEXEC | MFD_ALLOW_SEALING);
    CHECK(unsealed_fd >= 0);
    CHECK(ipc_sys_ftruncate(unsealed_fd, (off_t)f.size) == 0);
    STATUS(ipc_endpoint_open_fd(unsealed_fd, generation, IPC_ROLE_PRODUCER,
                                NULL, &endpoint), IPC_ABI_MISMATCH);
    CHECK(endpoint == NULL);
    /* 真實 session 的 fd attach 成功，close endpoint 不轉移或關閉 borrowed fd。 */
    STATUS(ipc_session_create(&f.config, &session), IPC_OK);
    uint8_t session_generation[16];
    STATUS(ipc_session_get_generation(session, session_generation), IPC_OK);
    const int session_fd = ipc_session_memfd(session);
    CHECK(session_fd >= 0);
    const int seals = ipc_sys_fcntl(session_fd, F_GET_SEALS, 0);
    CHECK(seals >= 0 && (seals & (F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_SEAL))
          == (F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_SEAL));
    CHECK(ipc_sys_ftruncate(session_fd, (off_t)(f.size + 64U)) == -1);
    STATUS(ipc_endpoint_open_fd(session_fd, session_generation, IPC_ROLE_PRODUCER,
                                NULL, &endpoint), IPC_OK);
    ipc_endpoint_close(endpoint);
    endpoint = NULL;
    CHECK(ipc_sys_fcntl(session_fd, F_GETFD, 0) >= 0);
cleanup:
    ipc_endpoint_close(endpoint);
    ipc_session_destroy(session);
    if (unsealed_fd >= 0) {
        (void)ipc_sys_close(unsealed_fd);
    }
    free(saved);
    fixture_close(&f);
    return failed;
}

static int unit_role(void)
{
    int failed = 0;
    fixture f = {0};
    ipc_endpoint *duplicate = NULL;
    CHECK(fixture_open(&f, 4, 0, false) == 0);
    STATUS(ipc_endpoint_open_mem(f.memory, f.size, generation, IPC_ROLE_PRODUCER,
                                 NULL, &f.producer), IPC_OK);
    STATUS(ipc_endpoint_open_mem(f.memory, f.size, generation, IPC_ROLE_PRODUCER,
                                 NULL, &duplicate), IPC_INVALID_STATE);
    CHECK(duplicate == NULL);
    STATUS(ipc_endpoint_open_mem(f.memory, f.size, generation, IPC_ROLE_CONSUMER,
                                 NULL, &f.consumer), IPC_OK);
    STATUS(ipc_endpoint_open_mem(f.memory, f.size, generation, IPC_ROLE_CONSUMER,
                                 NULL, &duplicate), IPC_INVALID_STATE);
    ipc_endpoint_close(f.producer);
    f.producer = NULL;
    STATUS(ipc_endpoint_open_mem(f.memory, f.size, generation, IPC_ROLE_PRODUCER,
                                 NULL, &duplicate), IPC_INVALID_STATE);
cleanup:
    ipc_endpoint_close(duplicate);
    fixture_close(&f);
    return failed;
}

static int unit_full_empty(void)
{
    int failed = 0;
    fixture f = {0};
    uint64_t received = 0;
    uint32_t length = 0;
    for (uint32_t mode = IPC_NOTIFY_POLL; mode <= IPC_NOTIFY_COND; ++mode) {
        CHECK(fixture_open(&f, 4, 0, false) == 0);
        /* 在 attach 前選模式，覆蓋 release 與 seq_cst 的發布路徑；此階段無通知。 */
        ((ipc_header *)f.memory)->notify_mode = mode;
        STATUS(ipc_endpoint_open_mem(f.memory, f.size, generation, IPC_ROLE_PRODUCER,
                                     NULL, &f.producer), IPC_OK);
        STATUS(ipc_endpoint_open_mem(f.memory, f.size, generation, IPC_ROLE_CONSUMER,
                                     NULL, &f.consumer), IPC_OK);
        atomic_store_explicit(&((ipc_header *)f.memory)->lifecycle_state,
                              IPC_STATE_RUNNING, memory_order_release);
        STATUS(ipc_try_recv(f.consumer, &received, sizeof(received), &length), IPC_WOULD_BLOCK);
        for (uint64_t i = 0; i < 4U; ++i) {
            STATUS(ipc_try_send(f.producer, &i, sizeof(i)), IPC_OK);
        }
        STATUS(ipc_try_send(f.producer, &received, sizeof(received)), IPC_WOULD_BLOCK);
        for (uint64_t i = 0; i < 4U; ++i) {
            STATUS(ipc_try_recv(f.consumer, &received, sizeof(received), &length), IPC_OK);
            CHECK(length == sizeof(received) && received == i);
        }
        STATUS(ipc_try_recv(f.consumer, &received, sizeof(received), &length), IPC_WOULD_BLOCK);
        fixture_close(&f);
    }
cleanup:
    fixture_close(&f);
    return failed;
}

static int unit_wraparound(void)
{
    int failed = 0;
    fixture f = {0};
    const uint64_t starts[] = {0, (UINT64_C(1) << 32U) - 5U};
    for (size_t run = 0; run < sizeof(starts) / sizeof(starts[0]); ++run) {
        CHECK(fixture_open(&f, 4, starts[run], true) == 0);
        for (uint64_t i = 0; i < 10000U; ++i) {
            const uint64_t sent = starts[run] + i;
            uint64_t received = 0;
            uint32_t length = 0;
            STATUS(ipc_try_send(f.producer, &sent, sizeof(sent)), IPC_OK);
            CHECK(slot_header(&f, sent)->sequence == sent);
            STATUS(ipc_try_recv(f.consumer, &received, sizeof(received), &length), IPC_OK);
            CHECK(length == sizeof(received) && received == sent);
        }
        CHECK(atomic_load_explicit(&((ipc_header *)f.memory)->head, memory_order_relaxed)
              == starts[run] + 10000U);
        fixture_close(&f);
    }
cleanup:
    fixture_close(&f);
    return failed;
}

static int unit_arguments(void)
{
    int failed = 0;
    fixture f = {0};
    uint8_t data[65] = {0};
    uint8_t *lease = NULL;
    uint32_t length = 0;
    CHECK(fixture_open(&f, 4, 0, true) == 0);
    STATUS(ipc_try_send(f.producer, data, 0), IPC_INVALID_ARGUMENT);
    STATUS(ipc_try_send(f.producer, data, 65), IPC_INVALID_ARGUMENT);
    CHECK(atomic_load_explicit(&((ipc_header *)f.memory)->tail, memory_order_relaxed) == 0);
    STATUS(ipc_send_claim(f.producer, &lease), IPC_OK);
    memcpy(lease, "abcdefgh", 8);
    STATUS(ipc_send_stage(f.producer, 0), IPC_INVALID_ARGUMENT);
    STATUS(ipc_send_stage(f.producer, 65), IPC_INVALID_ARGUMENT);
    STATUS(ipc_send_commit(f.producer, 8), IPC_OK);
    STATUS(ipc_try_recv(f.consumer, data, 4, &length), IPC_INVALID_ARGUMENT);
    CHECK(atomic_load_explicit(&((ipc_header *)f.memory)->head, memory_order_relaxed) == 0);
    STATUS(ipc_try_recv(f.consumer, data, sizeof(data), &length), IPC_OK);
    CHECK(length == 8U && memcmp(data, "abcdefgh", 8) == 0);
cleanup:
    fixture_close(&f);
    return failed;
}

static int unit_leases(void)
{
    int failed = 0;
    fixture f = {0};
    uint8_t *write_pointer = NULL;
    uint8_t *same_write = NULL;
    const uint8_t *read_pointer = NULL;
    const uint8_t *same_read = NULL;
    uint32_t length = 0;
    CHECK(fixture_open(&f, 4, 0, true) == 0);
    STATUS(ipc_send_stage(f.producer, 8), IPC_INVALID_STATE);
    STATUS(ipc_recv_defer(f.consumer), IPC_INVALID_STATE);
    STATUS(ipc_send_claim(f.producer, &write_pointer), IPC_OK);
    STATUS(ipc_send_claim(f.producer, &same_write), IPC_INVALID_STATE);
    STATUS(ipc_send_flush(f.producer), IPC_INVALID_STATE);
    STATUS(ipc_wait_writable(f.producer, UINT64_MAX), IPC_INVALID_STATE);
    ipc_send_cancel(f.producer);
    STATUS(ipc_send_claim(f.producer, &same_write), IPC_OK);
    CHECK(write_pointer == same_write);
    memset(same_write, 0x5a, 8);
    STATUS(ipc_send_commit(f.producer, 8), IPC_OK);
    STATUS(ipc_recv_peek(f.consumer, &read_pointer, &length), IPC_OK);
    STATUS(ipc_recv_peek(f.consumer, &same_read, &length), IPC_INVALID_STATE);
    STATUS(ipc_recv_flush(f.consumer), IPC_INVALID_STATE);
    STATUS(ipc_wait_readable(f.consumer, UINT64_MAX), IPC_INVALID_STATE);
    ipc_recv_unpeek(f.consumer);
    STATUS(ipc_recv_peek(f.consumer, &same_read, &length), IPC_OK);
    CHECK(read_pointer == same_read && length == 8U);
    STATUS(ipc_recv_release(f.consumer), IPC_OK);
cleanup:
    fixture_close(&f);
    return failed;
}

static int unit_states(void)
{
    int failed = 0;
    fixture f = {0};
    uint8_t *write_pointer = NULL;
    const uint8_t *read_pointer = NULL;
    uint32_t length = 0;
    static const int send_expected[] = {IPC_INVALID_STATE, IPC_INVALID_STATE, IPC_OK,
        IPC_SHUTTING_DOWN, IPC_SHUTTING_DOWN, IPC_SHUTTING_DOWN, IPC_SESSION_ABORTED};
    static const int recv_expected[] = {IPC_INVALID_STATE, IPC_INVALID_STATE, IPC_WOULD_BLOCK,
        IPC_WOULD_BLOCK, IPC_END_OF_STREAM, IPC_INVALID_STATE, IPC_SESSION_ABORTED};
    CHECK(fixture_open(&f, 4, 0, true) == 0);
    for (uint32_t state = IPC_STATE_INIT; state <= IPC_STATE_ABORTED; ++state) {
        atomic_store_explicit(&((ipc_header *)f.memory)->lifecycle_state, state, memory_order_release);
        STATUS(ipc_send_claim(f.producer, &write_pointer), send_expected[state]);
        ipc_send_cancel(f.producer);
        STATUS(ipc_recv_peek(f.consumer, &read_pointer, &length), recv_expected[state]);
    }
    atomic_store_explicit(&((ipc_header *)f.memory)->lifecycle_state, IPC_STATE_RUNNING,
                          memory_order_release);
    STATUS(ipc_send_claim(f.producer, &write_pointer), IPC_OK);
    memset(write_pointer, 0x66, 8);
    STATUS(ipc_send_stage(f.producer, 8), IPC_OK);
    atomic_store_explicit(&((ipc_header *)f.memory)->lifecycle_state, IPC_STATE_STOPPING,
                          memory_order_release);
    STATUS(ipc_send_flush(f.producer), IPC_OK);
    atomic_store_explicit(&((ipc_header *)f.memory)->lifecycle_state, IPC_STATE_DRAINING,
                          memory_order_release);
    STATUS(ipc_recv_peek(f.consumer, &read_pointer, &length), IPC_OK);
    CHECK(length == 8U && read_pointer[0] == 0x66U);
    STATUS(ipc_recv_release(f.consumer), IPC_OK);
    STATUS(ipc_recv_peek(f.consumer, &read_pointer, &length), IPC_END_OF_STREAM);
cleanup:
    fixture_close(&f);
    return failed;
}

static int stage_word(ipc_endpoint *producer, uint64_t value)
{
    uint8_t *pointer = NULL;
    int status = ipc_send_claim(producer, &pointer);
    if (status != IPC_OK) {
        return status;
    }
    memcpy(pointer, &value, sizeof(value));
    return ipc_send_stage(producer, sizeof(value));
}

static int unit_staging(void)
{
    int failed = 0;
    fixture f = {0};
    const uint8_t *read_pointer = NULL;
    uint8_t *write_pointer = NULL;
    uint32_t length = 0;
    CHECK(fixture_open(&f, 4, 0, true) == 0);
    for (uint64_t i = 0; i < 3U; ++i) {
        STATUS(stage_word(f.producer, i), IPC_OK);
    }
    STATUS(ipc_recv_peek(f.consumer, &read_pointer, &length), IPC_WOULD_BLOCK);
    STATUS(ipc_send_flush(f.producer), IPC_OK);
    for (uint64_t i = 0; i < 3U; ++i) {
        uint64_t received = UINT64_MAX;
        STATUS(ipc_try_recv(f.consumer, &received, sizeof(received), &length), IPC_OK);
        CHECK(received == i);
    }
    fixture_close(&f);
    CHECK(fixture_open(&f, 4, 0, true) == 0);
    for (uint64_t i = 0; i < 4U; ++i) {
        STATUS(stage_word(f.producer, i), IPC_OK);
    }
    STATUS(ipc_send_claim(f.producer, &write_pointer), IPC_WOULD_BLOCK);
    STATUS(ipc_send_flush(f.producer), IPC_OK);
    for (uint32_t i = 0; i < 2U; ++i) {
        STATUS(ipc_recv_peek(f.consumer, &read_pointer, &length), IPC_OK);
        STATUS(ipc_recv_defer(f.consumer), IPC_OK);
    }
    STATUS(ipc_send_claim(f.producer, &write_pointer), IPC_WOULD_BLOCK);
    STATUS(ipc_recv_flush(f.consumer), IPC_OK);
    STATUS(ipc_send_claim(f.producer, &write_pointer), IPC_OK);
    ipc_send_cancel(f.producer);
cleanup:
    fixture_close(&f);
    return failed;
}

static int unit_tamper(void)
{
    int failed = 0;
    fixture f = {0};
    uint64_t value = 42;
    const uint8_t *read_pointer = NULL;
    uint8_t *write_pointer = NULL;
    uint32_t length = 0;
    CHECK(fixture_open(&f, 4, 0, true) == 0);
    STATUS(ipc_try_send(f.producer, &value, sizeof(value)), IPC_OK);
    ipc_slot_header *slot = slot_header(&f, 0);
    slot->sequence = 1;
    STATUS(ipc_recv_peek(f.consumer, &read_pointer, &length), IPC_PROTOCOL_ERROR);
    slot->sequence = 0;
    slot->length = 0;
    STATUS(ipc_recv_peek(f.consumer, &read_pointer, &length), IPC_PROTOCOL_ERROR);
    slot->length = 65;
    STATUS(ipc_recv_peek(f.consumer, &read_pointer, &length), IPC_PROTOCOL_ERROR);
    slot->length = 8;
    slot->reserved = 1;
    STATUS(ipc_recv_peek(f.consumer, &read_pointer, &length), IPC_PROTOCOL_ERROR);
    slot->reserved = 0;
    atomic_store_explicit(&((ipc_header *)f.memory)->tail, 5, memory_order_release);
    STATUS(ipc_recv_peek(f.consumer, &read_pointer, &length), IPC_PROTOCOL_ERROR);
    fixture_close(&f);
    CHECK(fixture_open(&f, 4, 10, true) == 0);
    STATUS(stage_word(f.producer, 10), IPC_OK);
    STATUS(stage_word(f.producer, 11), IPC_OK);
    atomic_store_explicit(&((ipc_header *)f.memory)->head, 11, memory_order_release);
    STATUS(ipc_send_claim(f.producer, &write_pointer), IPC_PROTOCOL_ERROR);
    atomic_store_explicit(&((ipc_header *)f.memory)->head, 7, memory_order_release);
    STATUS(ipc_send_claim(f.producer, &write_pointer), IPC_PROTOCOL_ERROR);
    atomic_store_explicit(&((ipc_header *)f.memory)->head, 10, memory_order_release);
    STATUS(ipc_send_flush(f.producer), IPC_OK);
    STATUS(ipc_recv_peek(f.consumer, &read_pointer, &length), IPC_OK);
    STATUS(ipc_recv_defer(f.consumer), IPC_OK);
    atomic_store_explicit(&((ipc_header *)f.memory)->tail, 10, memory_order_release);
    STATUS(ipc_recv_peek(f.consumer, &read_pointer, &length), IPC_PROTOCOL_ERROR);
    atomic_store_explicit(&((ipc_header *)f.memory)->tail, 15, memory_order_release);
    STATUS(ipc_recv_peek(f.consumer, &read_pointer, &length), IPC_PROTOCOL_ERROR);
    fixture_close(&f);
    CHECK(fixture_open(&f, 4, 0, true) == 0);
    /* Attach 後不可重新信任共享的 layout 欄位。 */
    ((ipc_header *)f.memory)->capacity = 0;
    ((ipc_header *)f.memory)->max_payload = UINT32_MAX;
    ((ipc_header *)f.memory)->slot_stride = UINT32_MAX;
    ((ipc_header *)f.memory)->initial_position = UINT64_MAX;
    STATUS(ipc_try_send(f.producer, &value, 65), IPC_INVALID_ARGUMENT);
    STATUS(ipc_try_send(f.producer, &value, sizeof(value)), IPC_OK);
    uint64_t received = 0;
    STATUS(ipc_try_recv(f.consumer, &received, sizeof(received), &length), IPC_OK);
    CHECK(received == value && length == sizeof(value));
cleanup:
    fixture_close(&f);
    return failed;
}

static int unit_timeout(void)
{
    int failed = 0;
    fixture f = {0};
    const ipc_wait_opts options = {.spin_limit = 0, .wait_slice_ms = 50, .control_fd = -1};
    for (uint32_t mode = IPC_NOTIFY_POLL; mode <= IPC_NOTIFY_COND; ++mode) {
        uint64_t received = 0;
        uint32_t length = 0;
        ipc_wait_stats stats;
        CHECK(fixture_open(&f, 2, 0, false) == 0);
        CHECK(fixture_attach(&f, mode, &options) == 0);
        const uint64_t started = monotonic_ns();
        CHECK(started != 0);
        STATUS(ipc_recv_until(f.consumer, &received, sizeof(received), &length,
                              started + UINT64_C(200000000)), IPC_TIMEOUT);
        const uint64_t finished = monotonic_ns();
        CHECK(finished >= started);
        const uint64_t elapsed = finished - started;
        CHECK(elapsed >= UINT64_C(200000000) && elapsed <= UINT64_C(400000000));
        CHECK(length == 0);
        STATUS(ipc_endpoint_get_wait_stats(f.consumer, &stats), IPC_OK);
        CHECK(stats.op_timeouts == 1 && stats.late_ready == 0);
        CHECK(atomic_load_explicit(&((ipc_header *)f.memory)->not_empty_waiters,
                                   memory_order_acquire) == 0);
        CHECK(mode == IPC_NOTIFY_POLL ? stats.futex_waits == 0 : stats.futex_waits > 0);
        printf("U11 mode=%" PRIu32 " elapsed_ns=%" PRIu64 " futex_waits=%" PRIu64 "\n",
               mode, elapsed, stats.futex_waits);
        fixture_close(&f);
    }
cleanup:
    fixture_close(&f);
    return failed;
}

typedef struct pair_transfer {
    ipc_endpoint *endpoint;
    uint64_t deadline;
    uint64_t first;
    bool sending;
    int status;
    uint32_t completed;
} pair_transfer;

static void *transfer_two(void *argument)
{
    pair_transfer *context = argument;
    context->status = IPC_OK;
    for (uint64_t i = 0; i < 2U; ++i) {
        uint64_t value = context->first + i;
        if (context->sending) {
            context->status = ipc_send_until(context->endpoint, &value, sizeof(value),
                                             context->deadline);
        } else {
            uint32_t length = 0;
            context->status = ipc_recv_until(context->endpoint, &value, sizeof(value), &length,
                                             context->deadline);
            if (context->status == IPC_OK &&
                (length != sizeof(value) || value != context->first + i)) {
                context->status = IPC_PROTOCOL_ERROR;
            }
        }
        if (context->status != IPC_OK) {
            break;
        }
        context->completed += 1U;
    }
    return NULL;
}

static int unit_autoflush(void)
{
    int failed = 0;
    fixture f = {0};
    pthread_t helper;
    bool helper_started = false;
    pair_transfer context = {0};
    const ipc_wait_opts options = {.wait_slice_ms = 50, .control_fd = -1};
    for (uint32_t mode = IPC_NOTIFY_POLL; mode <= IPC_NOTIFY_COND; ++mode) {
        CHECK(fixture_open(&f, 2, 0, false) == 0);
        CHECK(fixture_attach(&f, mode, &options) == 0);
        STATUS(stage_word(f.producer, 0), IPC_OK);
        STATUS(stage_word(f.producer, 1), IPC_OK);
        CHECK(atomic_load_explicit(&((ipc_header *)f.memory)->tail, memory_order_acquire) == 0);
        context = (pair_transfer){.endpoint = f.consumer, .deadline = monotonic_ns() + UINT64_C(300000000),
                                  .first = 0, .sending = false};
        CHECK(pthread_create(&helper, NULL, transfer_two, &context) == 0);
        helper_started = true;
        STATUS(ipc_wait_writable(f.producer, context.deadline), IPC_OK);
        CHECK(pthread_join(helper, NULL) == 0);
        helper_started = false;
        CHECK(context.status == IPC_OK && context.completed == 2U);
        CHECK(f.producer->staged == 0);
        CHECK(atomic_load_explicit(&((ipc_header *)f.memory)->tail, memory_order_acquire) == 2);
        CHECK(atomic_load_explicit(&((ipc_header *)f.memory)->head, memory_order_acquire) == 2);
        fixture_close(&f);

        /* 對稱方向：Consumer 未釋放的格子必須在 wait_readable 前發布。 */
        CHECK(fixture_open(&f, 2, 0, false) == 0);
        CHECK(fixture_attach(&f, mode, &options) == 0);
        for (uint64_t i = 0; i < 2U; ++i) {
            const uint8_t *payload = NULL;
            uint32_t length = 0;
            STATUS(ipc_try_send(f.producer, &i, sizeof(i)), IPC_OK);
            STATUS(ipc_recv_peek(f.consumer, &payload, &length), IPC_OK);
            STATUS(ipc_recv_defer(f.consumer), IPC_OK);
        }
        CHECK(atomic_load_explicit(&((ipc_header *)f.memory)->head, memory_order_acquire) == 0);
        context = (pair_transfer){.endpoint = f.producer, .deadline = monotonic_ns() + UINT64_C(300000000),
                                  .first = 2, .sending = true};
        CHECK(pthread_create(&helper, NULL, transfer_two, &context) == 0);
        helper_started = true;
        STATUS(ipc_wait_readable(f.consumer, context.deadline), IPC_OK);
        CHECK(pthread_join(helper, NULL) == 0);
        helper_started = false;
        CHECK(context.status == IPC_OK && context.completed == 2U);
        CHECK(f.consumer->deferred == 0);
        for (uint64_t i = 2; i < 4U; ++i) {
            uint64_t received = 0;
            uint32_t length = 0;
            STATUS(ipc_try_recv(f.consumer, &received, sizeof(received), &length), IPC_OK);
            CHECK(length == sizeof(received) && received == i);
        }
        printf("U12 mode=%" PRIu32 " producer_and_consumer_autoflush=PASS\n", mode);
        fixture_close(&f);
    }
cleanup:
    if (helper_started) {
        (void)pthread_join(helper, NULL);
    }
    fixture_close(&f);
    return failed;
}

typedef struct threaded_context {
    ipc_endpoint *producer;
    ipc_endpoint *consumer;
    uint64_t deadline;
    uint32_t batch;
    _Atomic bool failed;
    int status[2];
    uint64_t completed[2];
} threaded_context;

static void fail_threads(threaded_context *context)
{
    if (!atomic_exchange_explicit(&context->failed, true, memory_order_relaxed)) {
        /* 僅供測試失敗清理：讓另一條仍在 futex 裡的執行緒立即離開。 */
        atomic_store_explicit(context->producer->state, IPC_STATE_ABORTED, memory_order_release);
        (void)atomic_fetch_add_explicit(context->producer->ne_epoch, 1, memory_order_release);
        (void)atomic_fetch_add_explicit(context->producer->nf_epoch, 1, memory_order_release);
        (void)ipc_sys_futex_wake(context->producer->ne_epoch, INT_MAX);
        (void)ipc_sys_futex_wake(context->producer->nf_epoch, INT_MAX);
    }
}

static uint64_t monotonic_ns(void)
{
    struct timespec now;
    if (ipc_sys_clock_gettime(CLOCK_MONOTONIC, &now) != 0) {
        return 0;
    }
    return (uint64_t)now.tv_sec * UINT64_C(1000000000) + (uint64_t)now.tv_nsec;
}

static bool stop_thread(threaded_context *context, uint64_t steps)
{
    if (atomic_load_explicit(&context->failed, memory_order_relaxed)) {
        return true;
    }
    if ((steps & UINT64_C(4095)) == 0) {
        const uint64_t now = monotonic_ns();
        if (now == 0 || now >= context->deadline) {
            fail_threads(context);
            return true;
        }
    }
    return false;
}

static void *thread_producer(void *argument)
{
    threaded_context *context = argument;
    uint64_t position = 0;
    uint64_t steps = 0;
    int status = IPC_OK;
    while (position < UINT64_C(1000000) && !stop_thread(context, steps++)) {
        if (context->batch == 1U) {
            status = ipc_try_send(context->producer, &position, sizeof(position));
        } else {
            uint8_t *pointer = NULL;
            status = ipc_send_claim(context->producer, &pointer);
            if (status == IPC_OK) {
                memcpy(pointer, &position, sizeof(position));
                status = ipc_send_stage(context->producer, sizeof(position));
            }
        }
        if (status == IPC_OK) {
            ++position;
            if (context->batch > 1U && position % context->batch == 0) {
                status = ipc_send_flush(context->producer);
            }
        } else if (status == IPC_WOULD_BLOCK) {
            status = ipc_wait_writable(context->producer, context->deadline);
        }
        if (status != IPC_OK) {
            fail_threads(context);
            break;
        }
    }
    if (position == UINT64_C(1000000) && status == IPC_OK) {
        status = ipc_send_flush(context->producer);
    }
    context->status[0] = status;
    context->completed[0] = position;
    return NULL;
}

static void *thread_consumer(void *argument)
{
    threaded_context *context = argument;
    uint64_t position = 0;
    uint64_t steps = 0;
    int status = IPC_OK;
    while (position < UINT64_C(1000000) && !stop_thread(context, steps++)) {
        uint64_t received = UINT64_MAX;
        uint32_t length = 0;
        if (context->batch == 1U) {
            status = ipc_try_recv(context->consumer, &received, sizeof(received), &length);
        } else {
            const uint8_t *pointer = NULL;
            status = ipc_recv_peek(context->consumer, &pointer, &length);
            if (status == IPC_OK) {
                if (length == sizeof(received)) {
                    memcpy(&received, pointer, sizeof(received));
                }
                status = ipc_recv_defer(context->consumer);
            }
        }
        if (status == IPC_OK) {
            if (length != sizeof(received) || received != position) {
                status = IPC_PROTOCOL_ERROR;
            } else {
                ++position;
                if (context->batch > 1U && position % context->batch == 0) {
                    status = ipc_recv_flush(context->consumer);
                }
            }
        } else if (status == IPC_WOULD_BLOCK) {
            status = ipc_wait_readable(context->consumer, context->deadline);
        }
        if (status != IPC_OK) {
            fail_threads(context);
            break;
        }
    }
    if (position == UINT64_C(1000000) && status == IPC_OK) {
        status = ipc_recv_flush(context->consumer);
    }
    context->status[1] = status;
    context->completed[1] = position;
    return NULL;
}

static int unit_threads(void)
{
    int failed = 0;
    fixture f = {0};
    const uint32_t batches[] = {1, 8};
    pthread_t producer_thread;
    pthread_t consumer_thread;
    bool producer_started = false;
    bool consumer_started = false;
    threaded_context context;
    memset(&context, 0, sizeof(context));
    atomic_init(&context.failed, false);
    for (uint32_t mode = IPC_NOTIFY_POLL; mode <= IPC_NOTIFY_COND; ++mode) {
      for (size_t run = 0; run < sizeof(batches) / sizeof(batches[0]); ++run) {
        ipc_wait_opts options = {.spin_limit = 64, .wait_slice_ms = 50,
                                 .spin_auto = run != 0U, .control_fd = -1};
        ipc_wait_stats producer_stats;
        ipc_wait_stats consumer_stats;
        CHECK(fixture_open(&f, 64, 0, false) == 0);
        CHECK(fixture_attach(&f, mode, &options) == 0);
        context.producer = f.producer;
        context.consumer = f.consumer;
        const uint64_t now = monotonic_ns();
        CHECK(now != 0);
        context.deadline = now + UINT64_C(30000000000);
        context.batch = batches[run];
        context.completed[0] = 0;
        context.completed[1] = 0;
        context.status[0] = IPC_OK;
        context.status[1] = IPC_OK;
        atomic_store_explicit(&context.failed, false, memory_order_relaxed);
        CHECK(pthread_create(&producer_thread, NULL, thread_producer, &context) == 0);
        producer_started = true;
        CHECK(pthread_create(&consumer_thread, NULL, thread_consumer, &context) == 0);
        consumer_started = true;
        CHECK(pthread_join(producer_thread, NULL) == 0);
        producer_started = false;
        CHECK(pthread_join(consumer_thread, NULL) == 0);
        consumer_started = false;
        if (atomic_load_explicit(&context.failed, memory_order_relaxed)
            || context.status[0] != IPC_OK || context.status[1] != IPC_OK
            || context.completed[0] != UINT64_C(1000000)
            || context.completed[1] != UINT64_C(1000000)) {
            fprintf(stderr, "FAIL U14 mode=%" PRIu32 " batch=%" PRIu32 " producer=%" PRIu64 "/%d consumer=%" PRIu64 "/%d\n",
                    mode, context.batch, context.completed[0], context.status[0],
                    context.completed[1], context.status[1]);
            failed = 1;
            goto cleanup;
        }
        STATUS(ipc_endpoint_get_wait_stats(f.producer, &producer_stats), IPC_OK);
        STATUS(ipc_endpoint_get_wait_stats(f.consumer, &consumer_stats), IPC_OK);
        if (mode == IPC_NOTIFY_POLL) {
            CHECK(producer_stats.futex_waits == 0 && consumer_stats.futex_waits == 0);
            CHECK(producer_stats.futex_wakes == 0 && consumer_stats.futex_wakes == 0);
        }
        printf("U14 mode=%" PRIu32 " batch=%" PRIu32 " count=1000000 futex_waits=%" PRIu64 "/%" PRIu64 "\n",
               mode, context.batch, producer_stats.futex_waits, consumer_stats.futex_waits);
        fixture_close(&f);
      }
    }
cleanup:
    if (producer_started || consumer_started) {
        fail_threads(&context);
    } else {
        atomic_store_explicit(&context.failed, true, memory_order_relaxed);
    }
    if (producer_started) {
        (void)pthread_join(producer_thread, NULL);
    }
    if (consumer_started) {
        (void)pthread_join(consumer_thread, NULL);
    }
    fixture_close(&f);
    return failed;
}

typedef struct fork_observation {
    _Atomic uint64_t received;
    _Atomic uint64_t late_ready;
    _Atomic uint64_t futex_waits;
    _Atomic uint64_t futex_eagain;
    _Atomic uint64_t slice_timeouts;
    _Atomic int status;
} fork_observation;

static int fork_consume(ipc_endpoint *consumer, fork_observation *observation, uint64_t deadline)
{
    uint64_t position = 0;
    int status = IPC_OK;
    ipc_wait_stats stats = {0};
    while (position < UINT64_C(200000)) {
        uint64_t received = UINT64_MAX;
        uint32_t length = 0;
        status = ipc_recv_until(consumer, &received, sizeof(received), &length, deadline);
        if (status != IPC_OK) {
            break;
        }
        if (length != sizeof(received) || received != position) {
            status = IPC_PROTOCOL_ERROR;
            break;
        }
        ++position;
    }
    if (ipc_endpoint_get_wait_stats(consumer, &stats) != IPC_OK) {
        status = IPC_SYSTEM_ERROR;
    }
    atomic_store_explicit(&observation->received, position, memory_order_relaxed);
    atomic_store_explicit(&observation->late_ready, stats.late_ready, memory_order_relaxed);
    atomic_store_explicit(&observation->futex_waits, stats.futex_waits, memory_order_relaxed);
    atomic_store_explicit(&observation->futex_eagain, stats.futex_eagain, memory_order_relaxed);
    atomic_store_explicit(&observation->slice_timeouts, stats.slice_timeouts, memory_order_relaxed);
    atomic_store_explicit(&observation->status, status, memory_order_release);
    return status == IPC_OK && position == UINT64_C(200000) ? 0 : 1;
}

static int unit_fork(void)
{
    int failed = 0;
    ipc_session *session = NULL;
    ipc_endpoint *producer = NULL;
    ipc_endpoint *consumer = NULL;
    fork_observation *observation = MAP_FAILED;
    pid_t child = -1;
    int child_status = 0;
    const ipc_wait_opts options = {.spin_limit = 0, .wait_slice_ms = 5000,
                                   .control_fd = -1, .pre_wait_sleep_ms = 20};
    const uint64_t started = monotonic_ns();
    CHECK(started != 0);
    /* 兩種模式共用一次 30 秒上限，保留 CTest 40 秒以前的 child 清理時間。 */
    const uint64_t deadline = started + UINT64_C(30000000000);
    for (uint32_t mode = IPC_NOTIFY_ALWAYS; mode <= IPC_NOTIFY_COND; ++mode) {
        const ipc_config config = {2, 64, mode, 0, 0};
        uint8_t session_generation[16];
        ipc_wait_stats producer_stats;
        observation = ipc_sys_mmap(NULL, IPC_HEADER_SIZE, PROT_READ | PROT_WRITE,
                                   MAP_SHARED | MAP_ANONYMOUS | MAP_POPULATE, -1, 0);
        CHECK(observation != MAP_FAILED);
        atomic_init(&observation->received, 0);
        atomic_init(&observation->late_ready, 0);
        atomic_init(&observation->futex_waits, 0);
        atomic_init(&observation->futex_eagain, 0);
        atomic_init(&observation->slice_timeouts, 0);
        atomic_init(&observation->status, IPC_INVALID_STATE);
        STATUS(ipc_session_create(&config, &session), IPC_OK);
        STATUS(ipc_session_get_generation(session, session_generation), IPC_OK);
        STATUS(ipc_endpoint_open_fd(ipc_session_memfd(session), session_generation,
                                    IPC_ROLE_PRODUCER, &options, &producer), IPC_OK);
        STATUS(ipc_endpoint_open_fd(ipc_session_memfd(session), session_generation,
                                    IPC_ROLE_CONSUMER, &options, &consumer), IPC_OK);
        ipc_session_set_state(session, IPC_STATE_RUNNING);
        CHECK(fflush(NULL) == 0);
        child = ipc_sys_fork();
        CHECK(child >= 0);
        if (child == 0) {
            int result;
            ipc_endpoint_close(producer);
            producer = NULL;
            ipc_session_destroy(session);
            session = NULL;
            result = fork_consume(consumer, observation, deadline);
            ipc_endpoint_close(consumer);
            (void)ipc_sys_munmap(observation, IPC_HEADER_SIZE);
            /* fork 前已 flush stdio；正常 exit 也讓 ASan 執行子程序清理檢查。 */
            exit(result);
        }
        ipc_endpoint_close(consumer);
        consumer = NULL;
        for (uint64_t position = 0; position < UINT64_C(200000); ++position) {
            STATUS(ipc_send_until(producer, &position, sizeof(position), deadline), IPC_OK);
        }
        for (;;) {
            const pid_t waited = ipc_sys_wait4(child, &child_status, WNOHANG, NULL);
            if (waited == child) {
                child = -1;
                break;
            }
            CHECK(waited == 0);
            const uint64_t now = monotonic_ns();
            CHECK(now != 0 && now < deadline);
            (void)ipc_sys_sched_yield();
        }
        CHECK(WIFEXITED(child_status) && WEXITSTATUS(child_status) == 0);
        CHECK(atomic_load_explicit(&observation->status, memory_order_acquire) == IPC_OK);
        CHECK(atomic_load_explicit(&observation->received, memory_order_relaxed) == UINT64_C(200000));
        STATUS(ipc_endpoint_get_wait_stats(producer, &producer_stats), IPC_OK);
        const uint64_t consumer_late = atomic_load_explicit(&observation->late_ready, memory_order_relaxed);
        CHECK(producer_stats.late_ready == 0 && consumer_late == 0);
        printf("U15 mode=%" PRIu32 " count=200000 late_ready=%" PRIu64 "/%" PRIu64
               " futex_waits=%" PRIu64 "/%" PRIu64 " eagain=%" PRIu64 "/%" PRIu64
               " slice_timeouts=%" PRIu64 "/%" PRIu64 "\n",
               mode, producer_stats.late_ready, consumer_late,
               producer_stats.futex_waits, atomic_load_explicit(&observation->futex_waits, memory_order_relaxed),
               producer_stats.futex_eagain, atomic_load_explicit(&observation->futex_eagain, memory_order_relaxed),
               producer_stats.slice_timeouts, atomic_load_explicit(&observation->slice_timeouts, memory_order_relaxed));
        ipc_endpoint_close(producer);
        producer = NULL;
        ipc_session_destroy(session);
        session = NULL;
        CHECK(ipc_sys_munmap(observation, IPC_HEADER_SIZE) == 0);
        observation = MAP_FAILED;
    }
cleanup:
    if (child > 0) {
        if (session != NULL) {
            (void)ipc_session_abort(session, 9);
        }
        (void)ipc_sys_kill(child, SIGKILL);
        (void)ipc_sys_wait4(child, &child_status, 0, NULL);
    }
    ipc_endpoint_close(consumer);
    ipc_endpoint_close(producer);
    ipc_session_destroy(session);
    if (observation != MAP_FAILED) {
        (void)ipc_sys_munmap(observation, IPC_HEADER_SIZE);
    }
    return failed;
}

int main(int argc, char **argv)
{
    static const struct { const char *name; int (*run)(void); } tests[] = {
        {"U1", unit_layout}, {"U2", unit_attach}, {"U3", unit_role},
        {"U4", unit_full_empty}, {"U5", unit_wraparound}, {"U6", unit_arguments},
        {"U7", unit_leases}, {"U8", unit_states}, {"U9", unit_staging},
        {"U10", unit_tamper}, {"U11", unit_timeout}, {"U12", unit_autoflush},
        {"U14", unit_threads}, {"U15", unit_fork}, {"U16", ipc_selftest_vectors},
        {"U17", ipc_selftest_spin}
    };
    if (argc != 2) {
        fprintf(stderr, "Usage: ipc-unit U1|U2|U3|U4|U5|U6|U7|U8|U9|U10|U11|U12|U13|U14|U15|U16|U17\n");
        return 2;
    }
    if (strcmp(argv[1], "U13") == 0) {
        return ipc_selftest_corrupt(1, 2000);
    }
    for (size_t i = 0; i < sizeof(tests) / sizeof(tests[0]); ++i) {
        if (strcmp(argv[1], tests[i].name) == 0) {
            const int result = tests[i].run();
            if (result == 0) {
                printf("PASS %s\n", tests[i].name);
            }
            return result;
        }
    }
    fprintf(stderr, "Unknown unit test: %s\n", argv[1]);
    return 2;
}
