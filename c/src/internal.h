#ifndef IPC_INTERNAL_H
#define IPC_INTERNAL_H

#include "ipc.h"
#include "ipc_sys.h"
#include <stdbool.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>

enum { IPC_HEADER_BYTES = 4096, IPC_SLOT_HEADER_BYTES = 16 };

typedef struct ipc_header {
    uint8_t magic[8];
    uint32_t abi_version;
    uint32_t header_size;
    uint8_t generation[16];
    uint32_t capacity;
    uint32_t max_payload;
    uint32_t slot_stride;
    uint32_t flags;
    uint64_t total_bytes;
    uint32_t notify_mode;
    uint32_t reserved;
    uint64_t initial_position;
    uint8_t pad_048[0x80 - 0x48];
    _Atomic uint32_t lifecycle_state;
    _Atomic uint32_t abort_reason;
    _Atomic uint32_t bench_phase;
    uint8_t pad_08c[0x100 - 0x08c];
    _Alignas(64) _Atomic uint64_t head;
    uint8_t pad_108[0x180 - 0x108];
    _Atomic uint64_t tail;
    uint8_t pad_188[0x200 - 0x188];
    _Atomic uint32_t not_empty_epoch;
    uint8_t pad_204[0x240 - 0x204];
    _Atomic uint32_t not_empty_waiters;
    uint8_t pad_244[0x280 - 0x244];
    _Atomic uint32_t not_full_epoch;
    uint8_t pad_284[0x2c0 - 0x284];
    _Atomic uint32_t not_full_waiters;
    uint8_t pad_2c4[0x300 - 0x2c4];
    _Atomic uint32_t producer_attached;
    uint8_t pad_304[0x340 - 0x304];
    _Atomic uint32_t consumer_attached;
    uint8_t pad_344[0x1000 - 0x344];
} ipc_header;

typedef struct ipc_slot_header {
    uint64_t sequence;
    uint32_t length;
    uint32_t reserved;
} ipc_slot_header;

struct ipc_region {
    void *base;
    size_t size;
    bool owns_mapping;
    ipc_config config;
    uint32_t slot_stride;
    uint8_t generation[16];
};

struct ipc_session {
    int fd;
    void *base;
    size_t size;
    uint8_t generation[16];
};

typedef struct ipc_spin_state {
    uint32_t limit;
    uint64_t waits;
} ipc_spin_state;

typedef enum ipc_hook_point {
    IPC_HOOK_BEFORE_SLOT_WRITE,
    IPC_HOOK_BEFORE_TAIL_PUBLISH,
    IPC_HOOK_AFTER_TAIL_PUBLISH,
    IPC_HOOK_AFTER_WAKE,
    IPC_HOOK_BEFORE_WAIT,
    IPC_HOOK_BEFORE_SLOT_READ,
    IPC_HOOK_BEFORE_HEAD_RELEASE,
    IPC_HOOK_AFTER_HEAD_RELEASE,
    IPC_HOOK_PRE_WAIT
} ipc_hook_point;

struct ipc_endpoint {
    struct ipc_region region;
    ipc_role role;
    ipc_wait_opts opts;
    uint64_t tail_local;
    uint64_t head_local;
    uint32_t staged;
    uint32_t deferred;
    bool claimed;
    bool peeked;
    _Atomic uint64_t *head;
    _Atomic uint64_t *tail;
    _Atomic uint32_t *state;
    _Atomic uint32_t *ne_epoch;
    _Atomic uint32_t *nf_epoch;
    _Atomic uint32_t *ne_waiters;
    _Atomic uint32_t *nf_waiters;
    ipc_spin_state spin;
    ipc_wait_stats wait_stats;
    uint64_t chaos_state;
    bool pre_wait_sleep_done;
    bool crash_enabled;
    ipc_hook_point crash_point;
    uint64_t crash_n;
    uint64_t crash_wait_count;
    uint64_t would_block;
};

void ipc_spin_init(ipc_spin_state *spin);
void ipc_wait_initialize(ipc_endpoint *endpoint);
uint32_t ipc_spin_limit(ipc_spin_state *spin);
void ipc_spin_feedback(ipc_spin_state *spin, bool satisfied, uint32_t spins);
void ipc_hook(ipc_endpoint *endpoint, ipc_hook_point point);
int ipc_notify_not_empty(ipc_endpoint *endpoint);
int ipc_notify_not_full(ipc_endpoint *endpoint);
/* Controller 用此介面接收 wake 失敗；固定的公開 void API 仍保留。 */
int ipc_session_transition_checked(ipc_session *session, uint32_t state);

int ipc_region_open_fd(int fd, const uint8_t generation[16], struct ipc_region *out);
int ipc_region_open_mem(void *base, size_t size, const uint8_t generation[16], struct ipc_region *out);
void ipc_region_close(struct ipc_region *region);
int ipc_layout_validate(const void *base, size_t size, const uint8_t generation[16],
                        struct ipc_region *out);

#endif
