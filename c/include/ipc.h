#ifndef SHM_IPC_H
#define SHM_IPC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define IPC_HEADER_SIZE 4096U
#define IPC_ABI_VERSION 1U
#define IPC_CAPACITY_MIN 2U
#define IPC_CAPACITY_MAX 65536U
#define IPC_PAYLOAD_MIN 64U
#define IPC_PAYLOAD_MAX 4096U

typedef enum ipc_status {
    IPC_OK = 0,
    IPC_WOULD_BLOCK = 1,
    IPC_TIMEOUT = 2,
    IPC_END_OF_STREAM = 3,
    IPC_SHUTTING_DOWN = 4,
    IPC_INVALID_ARGUMENT = 5,
    IPC_INVALID_STATE = 6,
    IPC_ABI_MISMATCH = 7,
    IPC_SESSION_ABORTED = 8,
    IPC_PROTOCOL_ERROR = 9,
    IPC_SYSTEM_ERROR = 10,
    IPC_PEER_LOST = 11
} ipc_status;

typedef enum ipc_role {
    IPC_ROLE_PRODUCER = 1,
    IPC_ROLE_CONSUMER = 2
} ipc_role;

typedef enum ipc_lifecycle {
    IPC_STATE_INIT = 0,
    IPC_STATE_READY = 1,
    IPC_STATE_RUNNING = 2,
    IPC_STATE_STOPPING = 3,
    IPC_STATE_DRAINING = 4,
    IPC_STATE_STOPPED = 5,
    IPC_STATE_ABORTED = 6
} ipc_lifecycle;

typedef enum ipc_notify_mode {
    IPC_NOTIFY_POLL = 0,
    IPC_NOTIFY_ALWAYS = 1,
    IPC_NOTIFY_COND = 2
} ipc_notify_mode;

typedef struct ipc_config {
    uint32_t capacity;
    uint32_t max_payload;
    uint32_t notify_mode;
    uint32_t flags;
    uint64_t initial_position;
} ipc_config;

typedef struct ipc_wait_opts {
    uint32_t spin_limit;
    uint32_t wait_slice_ms;
    bool spin_auto;
    int control_fd;
    uint32_t pre_wait_sleep_ms;
    bool chaos_enabled;
    uint64_t chaos_seed;
} ipc_wait_opts;

typedef struct ipc_wait_stats {
    uint64_t spins;
    uint64_t flushes;
    uint64_t futex_waits;
    uint64_t futex_wakes;
    uint64_t futex_eagain;
    uint64_t futex_eintr;
    uint64_t slice_timeouts;
    uint64_t late_ready;
    uint64_t op_timeouts;
    uint32_t spin_limit_final;
    bool woke_from_futex;
} ipc_wait_stats;

typedef struct ipc_session ipc_session;
typedef struct ipc_endpoint ipc_endpoint;

/* 呼叫端提供的記憶體需保持有效且至少 64-byte 對齊；大小必須與 layout 相符。 */
int ipc_layout_size(const ipc_config *cfg, uint32_t *stride, size_t *size);
int ipc_region_initialize(void *base, size_t size, const ipc_config *cfg,
                          const uint8_t generation[16]);

int ipc_session_create(const ipc_config *cfg, ipc_session **out);
int ipc_session_memfd(const ipc_session *session);
int ipc_session_get_generation(const ipc_session *session, uint8_t generation[16]);
void ipc_session_set_state(ipc_session *session, uint32_t state);
int ipc_session_abort(ipc_session *session, uint32_t reason);
void ipc_session_destroy(ipc_session *session);

/* fd 由呼叫端持有；endpoint 只擁有自己建立的 mapping。
 * opts 為 NULL 時採 spin=0、slice=50ms、control_fd=-1。
 * 自訂 opts 的 control_fd=-1 表示不監看；非負值借用一個控制 socket。
 * wait_slice_ms=0 使用預設 50ms；啟用 control fd 時每次等待切片最多 50ms。
 */
int ipc_endpoint_open_fd(int memfd, const uint8_t generation[16], ipc_role role,
                         const ipc_wait_opts *opts, ipc_endpoint **out);
int ipc_endpoint_open_mem(void *base, size_t size, const uint8_t generation[16], ipc_role role,
                          const ipc_wait_opts *opts, ipc_endpoint **out);
void ipc_endpoint_close(ipc_endpoint *endpoint);

/* Lease 指向可被對端改寫的共享區；解析不可信內容前須先複製到自己的 buffer。
 * send 指標在 stage/cancel 前有效；recv 指標在 defer/unpeek 前有效。
 * 64-bit position 不得繞回；本版不提供 crash 後重附著或原地修復。
 */
int ipc_send_claim(ipc_endpoint *endpoint, uint8_t **payload);
int ipc_send_stage(ipc_endpoint *endpoint, uint32_t len);
int ipc_send_flush(ipc_endpoint *endpoint);
int ipc_send_commit(ipc_endpoint *endpoint, uint32_t len);
void ipc_send_cancel(ipc_endpoint *endpoint);
int ipc_recv_peek(ipc_endpoint *endpoint, const uint8_t **payload, uint32_t *len);
int ipc_recv_defer(ipc_endpoint *endpoint);
int ipc_recv_flush(ipc_endpoint *endpoint);
int ipc_recv_release(ipc_endpoint *endpoint);
void ipc_recv_unpeek(ipc_endpoint *endpoint);

int ipc_try_send(ipc_endpoint *endpoint, const void *data, uint32_t len);
int ipc_try_recv(ipc_endpoint *endpoint, void *buffer, uint32_t capacity, uint32_t *len);

/* deadline_ns 為 CLOCK_MONOTONIC 絕對時間；等待前會發布 staged/deferred。
 * wait_* 的 OK 表示可再嘗試資料介面，EOS/ABORT/協定錯誤由該次操作回報。
 */
int ipc_wait_writable(ipc_endpoint *endpoint, uint64_t deadline_ns);
int ipc_wait_readable(ipc_endpoint *endpoint, uint64_t deadline_ns);
int ipc_send_until(ipc_endpoint *endpoint, const void *data, uint32_t len, uint64_t deadline_ns);
int ipc_recv_until(ipc_endpoint *endpoint, void *buffer, uint32_t capacity,
                    uint32_t *len, uint64_t deadline_ns);

/* Endpoint 僅由一條執行緒操作；讀取統計也須在同一 owner 或停止操作後進行。 */
int ipc_endpoint_get_wait_stats(const ipc_endpoint *endpoint, ipc_wait_stats *out);
/* 成功 peek 後消耗此標記，避免下一筆 fast-path 樣本被誤算為 futex 返回樣本。 */
bool ipc_endpoint_take_wait_wake(ipc_endpoint *endpoint);

#endif
