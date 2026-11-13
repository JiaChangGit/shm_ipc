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
} ipc_wait_opts;

typedef struct ipc_session ipc_session;
typedef struct ipc_endpoint ipc_endpoint;

/* 呼叫端提供的記憶體需保持有效且至少 64-byte 對齊；大小必須與 layout 相符。 */
int ipc_layout_size(const ipc_config *cfg, uint32_t *stride, size_t *size);
int ipc_region_initialize(void *base, size_t size, const ipc_config *cfg,
                          const uint8_t generation[16]);

int ipc_session_create(const ipc_config *cfg, ipc_session **out);
int ipc_session_memfd(const ipc_session *session);
int ipc_session_get_generation(const ipc_session *session, uint8_t generation[16]);
/* Phase 2 只發布 state；通知在 Phase 3 補齊。 */
void ipc_session_set_state(ipc_session *session, uint32_t state);
int ipc_session_abort(ipc_session *session, uint32_t reason);
void ipc_session_destroy(ipc_session *session);

/* fd 由呼叫端持有；endpoint 只擁有自己建立的 mapping。opts 可為 NULL。 */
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

/* 阻塞、deadline 與通知介面於 Phase 3 實作，此階段不提供 stub。 */

#endif
