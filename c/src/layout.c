#include "internal.h"

#include <limits.h>
#include <string.h>

#define CHECK_OFFSET(member, expected) \
    _Static_assert(offsetof(ipc_header, member) == (expected), "header offset: " #member)

_Static_assert(sizeof(void *) == 8, "x86-64 pointers required");
_Static_assert(sizeof(size_t) == 8, "64-bit size_t required");
_Static_assert(sizeof(_Atomic uint32_t) == 4, "32-bit atomic ABI required");
_Static_assert(sizeof(_Atomic uint64_t) == 8, "64-bit atomic ABI required");
_Static_assert(_Alignof(_Atomic uint32_t) == 4, "32-bit atomic alignment required");
_Static_assert(_Alignof(_Atomic uint64_t) == 8, "64-bit atomic alignment required");
_Static_assert(ATOMIC_INT_LOCK_FREE == 2, "32-bit atomics must be lock-free");
_Static_assert(ATOMIC_LONG_LOCK_FREE == 2, "64-bit atomics must be lock-free");
_Static_assert(ATOMIC_LLONG_LOCK_FREE == 2, "long long atomics must be lock-free");
_Static_assert(sizeof(ipc_header) == 4096, "header size");
_Static_assert(_Alignof(ipc_header) == 64, "header alignment");
CHECK_OFFSET(magic, 0x000);
CHECK_OFFSET(abi_version, 0x008);
CHECK_OFFSET(header_size, 0x00c);
CHECK_OFFSET(generation, 0x010);
CHECK_OFFSET(capacity, 0x020);
CHECK_OFFSET(max_payload, 0x024);
CHECK_OFFSET(slot_stride, 0x028);
CHECK_OFFSET(flags, 0x02c);
CHECK_OFFSET(total_bytes, 0x030);
CHECK_OFFSET(notify_mode, 0x038);
CHECK_OFFSET(reserved, 0x03c);
CHECK_OFFSET(initial_position, 0x040);
CHECK_OFFSET(lifecycle_state, 0x080);
CHECK_OFFSET(abort_reason, 0x084);
CHECK_OFFSET(bench_phase, 0x088);
CHECK_OFFSET(head, 0x100);
CHECK_OFFSET(tail, 0x180);
CHECK_OFFSET(not_empty_epoch, 0x200);
CHECK_OFFSET(not_empty_waiters, 0x240);
CHECK_OFFSET(not_full_epoch, 0x280);
CHECK_OFFSET(not_full_waiters, 0x2c0);
CHECK_OFFSET(producer_attached, 0x300);
CHECK_OFFSET(consumer_attached, 0x340);
_Static_assert(sizeof(ipc_slot_header) == 16, "slot metadata size");
_Static_assert(_Alignof(ipc_slot_header) == 8, "slot metadata alignment");
_Static_assert(offsetof(ipc_slot_header, sequence) == 0, "slot sequence offset");
_Static_assert(offsetof(ipc_slot_header, length) == 8, "slot length offset");
_Static_assert(offsetof(ipc_slot_header, reserved) == 12, "slot reserved offset");

int ipc_layout_size(const ipc_config *cfg, uint32_t *stride, size_t *size)
{
    uint32_t calculated_stride;
    uint64_t calculated_size;
    if (cfg == NULL || stride == NULL || size == NULL) {
        return IPC_INVALID_ARGUMENT;
    }
    if (cfg->capacity < IPC_CAPACITY_MIN || cfg->capacity > IPC_CAPACITY_MAX ||
        (cfg->capacity & (cfg->capacity - 1U)) != 0U ||
        cfg->max_payload < IPC_PAYLOAD_MIN || cfg->max_payload > IPC_PAYLOAD_MAX ||
        cfg->notify_mode > IPC_NOTIFY_COND || cfg->flags != 0U) {
        return IPC_INVALID_ARGUMENT;
    }
    calculated_stride = (IPC_SLOT_HEADER_BYTES + cfg->max_payload + 63U) & ~UINT32_C(63);
    calculated_size = (uint64_t)IPC_HEADER_SIZE + (uint64_t)cfg->capacity * calculated_stride;
    if (calculated_size > SIZE_MAX) {
        return IPC_INVALID_ARGUMENT;
    }
    *stride = calculated_stride;
    *size = (size_t)calculated_size;
    return IPC_OK;
}

int ipc_region_initialize(void *base, size_t size, const ipc_config *cfg,
                          const uint8_t generation[16])
{
    uint32_t stride = 0;
    size_t required_size = 0;
    ipc_header *header;
    int result = ipc_layout_size(cfg, &stride, &required_size);
    if (result != IPC_OK || base == NULL || generation == NULL ||
        (uintptr_t)base % _Alignof(ipc_header) != 0U || size != required_size) {
        return IPC_INVALID_ARGUMENT;
    }
    memset(base, 0, size);
    header = base;
    memcpy(header->magic, "SIPC0001", 8);
    header->abi_version = IPC_ABI_VERSION;
    header->header_size = IPC_HEADER_SIZE;
    memcpy(header->generation, generation, 16);
    header->capacity = cfg->capacity;
    header->max_payload = cfg->max_payload;
    header->slot_stride = stride;
    header->flags = cfg->flags;
    header->total_bytes = (uint64_t)size;
    header->notify_mode = cfg->notify_mode;
    header->initial_position = cfg->initial_position;
    atomic_init(&header->lifecycle_state, IPC_STATE_INIT);
    atomic_init(&header->abort_reason, 0U);
    atomic_init(&header->bench_phase, 0U);
    atomic_init(&header->head, cfg->initial_position);
    atomic_init(&header->tail, cfg->initial_position);
    atomic_init(&header->not_empty_epoch, 0U);
    atomic_init(&header->not_empty_waiters, 0U);
    atomic_init(&header->not_full_epoch, 0U);
    atomic_init(&header->not_full_waiters, 0U);
    atomic_init(&header->producer_attached, 0U);
    atomic_init(&header->consumer_attached, 0U);
    atomic_store_explicit(&header->lifecycle_state, IPC_STATE_READY, memory_order_release);
    return IPC_OK;
}

int ipc_layout_validate(const void *base, size_t size, const uint8_t generation[16],
                        struct ipc_region *out)
{
    const volatile ipc_header *header;
    uint8_t magic[8];
    uint8_t observed_generation[16];
    uint32_t abi_version;
    uint32_t header_size;
    uint32_t observed_stride;
    uint32_t reserved;
    uint64_t observed_total;
    uint32_t expected_stride = 0;
    size_t expected_size = 0;
    ipc_config cfg;
    if (base == NULL || generation == NULL || out == NULL || size < IPC_HEADER_SIZE ||
        (uintptr_t)base % _Alignof(ipc_header) != 0U) {
        return IPC_ABI_MISMATCH;
    }
    header = base;
    /* 每個不變欄位只取一次；通過驗證後的運算只使用這些區域副本。
     * 要靠 volatile 才成立：少了它，編譯器可以再讀一次記憶體，不用留著的副本（D012）。 */
    for (size_t i = 0; i < sizeof(magic); ++i) {
        magic[i] = header->magic[i];
    }
    abi_version = header->abi_version;
    header_size = header->header_size;
    for (size_t i = 0; i < sizeof(observed_generation); ++i) {
        observed_generation[i] = header->generation[i];
    }
    cfg.capacity = header->capacity;
    cfg.max_payload = header->max_payload;
    observed_stride = header->slot_stride;
    cfg.flags = header->flags;
    observed_total = header->total_bytes;
    cfg.notify_mode = header->notify_mode;
    reserved = header->reserved;
    cfg.initial_position = header->initial_position;
    if (memcmp(magic, "SIPC0001", sizeof(magic)) != 0 || abi_version != IPC_ABI_VERSION ||
        header_size != IPC_HEADER_SIZE || memcmp(observed_generation, generation, 16) != 0 ||
        ipc_layout_size(&cfg, &expected_stride, &expected_size) != IPC_OK ||
        observed_stride != expected_stride || observed_total != (uint64_t)expected_size ||
        expected_size != size || reserved != 0U) {
        return IPC_ABI_MISMATCH;
    }
    if (atomic_load_explicit(&header->lifecycle_state, memory_order_acquire) != IPC_STATE_READY) {
        return IPC_INVALID_STATE;
    }
    memset(out, 0, sizeof(*out));
    out->config = cfg;
    out->slot_stride = expected_stride;
    memcpy(out->generation, observed_generation, sizeof(out->generation));
    return IPC_OK;
}
