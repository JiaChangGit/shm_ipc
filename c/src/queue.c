#include "internal.h"

#include <string.h>

static uint8_t *slot_address(const ipc_endpoint *endpoint, uint64_t position)
{
    const uint64_t index = position & ((uint64_t)endpoint->region.config.capacity - 1U);
    const uint64_t offset = (uint64_t)IPC_HEADER_SIZE +
                            index * (uint64_t)endpoint->region.slot_stride;

    /* 位移只使用 attach 時驗證並保存的資料，不重讀共享 header。 */
    return (uint8_t *)endpoint->region.base + (size_t)offset;
}

int ipc_send_claim(ipc_endpoint *endpoint, uint8_t **payload)
{
    uint32_t state;
    uint64_t position;
    uint64_t head;
    uint64_t used;

    if (endpoint == NULL || payload == NULL) {
        return IPC_INVALID_ARGUMENT;
    }
    *payload = NULL;
    if (endpoint->role != IPC_ROLE_PRODUCER) {
        return IPC_INVALID_STATE;
    }
    state = atomic_load_explicit(endpoint->state, memory_order_acquire);
    if (state == IPC_STATE_ABORTED) {
        return IPC_SESSION_ABORTED;
    }
    if (state == IPC_STATE_STOPPING || state == IPC_STATE_DRAINING ||
        state == IPC_STATE_STOPPED) {
        return IPC_SHUTTING_DOWN;
    }
    if (state != IPC_STATE_RUNNING || endpoint->claimed) {
        return IPC_INVALID_STATE;
    }

    position = endpoint->tail_local + (uint64_t)endpoint->staged;
    head = atomic_load_explicit(endpoint->head, memory_order_acquire);
    used = position - head;
    if (used > (uint64_t)endpoint->region.config.capacity ||
        used < (uint64_t)endpoint->staged) {
        return IPC_PROTOCOL_ERROR;
    }
    if (used == (uint64_t)endpoint->region.config.capacity) {
        endpoint->would_block += 1U;
        return IPC_WOULD_BLOCK;
    }

    endpoint->claimed = true;
    ipc_hook(endpoint, IPC_HOOK_BEFORE_SLOT_WRITE);
    *payload = slot_address(endpoint, position) + IPC_SLOT_HEADER_BYTES;
    return IPC_OK;
}

int ipc_send_stage(ipc_endpoint *endpoint, uint32_t len)
{
    uint64_t position;
    ipc_slot_header *slot;

    if (endpoint == NULL) {
        return IPC_INVALID_ARGUMENT;
    }
    if (endpoint->role != IPC_ROLE_PRODUCER || !endpoint->claimed) {
        return IPC_INVALID_STATE;
    }
    if (len == 0 || len > endpoint->region.config.max_payload) {
        return IPC_INVALID_ARGUMENT;
    }

    position = endpoint->tail_local + (uint64_t)endpoint->staged;
    slot = (ipc_slot_header *)slot_address(endpoint, position);
    slot->sequence = position;
    slot->length = len;
    slot->reserved = 0;
    endpoint->staged += 1U;
    endpoint->claimed = false;
    return IPC_OK;
}

int ipc_send_flush(ipc_endpoint *endpoint)
{
    uint64_t published;

    if (endpoint == NULL) {
        return IPC_INVALID_ARGUMENT;
    }
    if (endpoint->role != IPC_ROLE_PRODUCER || endpoint->claimed) {
        return IPC_INVALID_STATE;
    }
    if (endpoint->staged == 0) {
        return IPC_OK;
    }

    /* 不檢查 state：STOPPING 後仍須發布已完成的 staged 訊息。 */
    published = endpoint->tail_local + (uint64_t)endpoint->staged;
    ipc_hook(endpoint, IPC_HOOK_BEFORE_TAIL_PUBLISH);
    /* 以常數呼叫 atomic：GCC 會把執行期的 memory_order 提升為 seq_cst。 */
    if (endpoint->region.config.notify_mode == IPC_NOTIFY_COND) {
        atomic_store_explicit(endpoint->tail, published, memory_order_seq_cst);
    } else {
        atomic_store_explicit(endpoint->tail, published, memory_order_release);
    }
    endpoint->tail_local = published;
    endpoint->staged = 0;
    ipc_hook(endpoint, IPC_HOOK_AFTER_TAIL_PUBLISH);
    return ipc_notify_not_empty(endpoint);
}

int ipc_send_commit(ipc_endpoint *endpoint, uint32_t len)
{
    const int status = ipc_send_stage(endpoint, len);

    return status == IPC_OK ? ipc_send_flush(endpoint) : status;
}

void ipc_send_cancel(ipc_endpoint *endpoint)
{
    if (endpoint != NULL && endpoint->role == IPC_ROLE_PRODUCER) {
        endpoint->claimed = false;
    }
}

int ipc_recv_peek(ipc_endpoint *endpoint, const uint8_t **payload, uint32_t *len)
{
    uint32_t state;
    uint64_t position;
    uint64_t tail;
    uint64_t available;
    uint8_t *address;
    const volatile ipc_slot_header *slot;
    uint64_t sequence;
    uint32_t length;
    uint32_t reserved;

    if (endpoint == NULL || payload == NULL || len == NULL) {
        return IPC_INVALID_ARGUMENT;
    }
    *payload = NULL;
    *len = 0;
    if (endpoint->role != IPC_ROLE_CONSUMER) {
        return IPC_INVALID_STATE;
    }

    /* EOS 依這次的 state 快照判斷；state 必須先於 tail 讀取。 */
    state = atomic_load_explicit(endpoint->state, memory_order_acquire);
    if (state == IPC_STATE_ABORTED) {
        return IPC_SESSION_ABORTED;
    }
    if ((state != IPC_STATE_RUNNING && state != IPC_STATE_STOPPING &&
         state != IPC_STATE_DRAINING) || endpoint->peeked) {
        return IPC_INVALID_STATE;
    }

    position = endpoint->head_local + (uint64_t)endpoint->deferred;
    tail = atomic_load_explicit(endpoint->tail, memory_order_acquire);
    available = tail - position;
    if (available > (uint64_t)(endpoint->region.config.capacity - endpoint->deferred)) {
        return IPC_PROTOCOL_ERROR;
    }
    if (available == 0) {
        if (state != IPC_STATE_DRAINING) {
            endpoint->would_block += 1U;
        }
        return state == IPC_STATE_DRAINING ? IPC_END_OF_STREAM : IPC_WOULD_BLOCK;
    }

    address = slot_address(endpoint, position);
    ipc_hook(endpoint, IPC_HOOK_BEFORE_SLOT_READ);
    slot = (const volatile ipc_slot_header *)address;
    /* volatile 限制欄位只取一次；跨執行緒可見性仍由 tail 的 acquire 保護。 */
    sequence = slot->sequence;
    length = slot->length;
    reserved = slot->reserved;
    if (sequence != position || length == 0 ||
        length > endpoint->region.config.max_payload || reserved != 0) {
        return IPC_PROTOCOL_ERROR;
    }

    endpoint->peeked = true;
    *payload = address + IPC_SLOT_HEADER_BYTES;
    *len = length;
    return IPC_OK;
}

int ipc_recv_defer(ipc_endpoint *endpoint)
{
    if (endpoint == NULL) {
        return IPC_INVALID_ARGUMENT;
    }
    if (endpoint->role != IPC_ROLE_CONSUMER || !endpoint->peeked) {
        return IPC_INVALID_STATE;
    }
    endpoint->deferred += 1U;
    endpoint->peeked = false;
    return IPC_OK;
}

int ipc_recv_flush(ipc_endpoint *endpoint)
{
    uint64_t released;

    if (endpoint == NULL) {
        return IPC_INVALID_ARGUMENT;
    }
    if (endpoint->role != IPC_ROLE_CONSUMER || endpoint->peeked) {
        return IPC_INVALID_STATE;
    }
    if (endpoint->deferred == 0) {
        return IPC_OK;
    }

    released = endpoint->head_local + (uint64_t)endpoint->deferred;
    ipc_hook(endpoint, IPC_HOOK_BEFORE_HEAD_RELEASE);
    if (endpoint->region.config.notify_mode == IPC_NOTIFY_COND) {
        atomic_store_explicit(endpoint->head, released, memory_order_seq_cst);
    } else {
        atomic_store_explicit(endpoint->head, released, memory_order_release);
    }
    endpoint->head_local = released;
    endpoint->deferred = 0;
    ipc_hook(endpoint, IPC_HOOK_AFTER_HEAD_RELEASE);
    return ipc_notify_not_full(endpoint);
}

int ipc_recv_release(ipc_endpoint *endpoint)
{
    const int status = ipc_recv_defer(endpoint);

    return status == IPC_OK ? ipc_recv_flush(endpoint) : status;
}

void ipc_recv_unpeek(ipc_endpoint *endpoint)
{
    if (endpoint != NULL && endpoint->role == IPC_ROLE_CONSUMER) {
        endpoint->peeked = false;
    }
}

int ipc_try_send(ipc_endpoint *endpoint, const void *data, uint32_t len)
{
    uint8_t *payload = NULL;
    int status;

    if (endpoint == NULL || data == NULL || len == 0 ||
        len > endpoint->region.config.max_payload) {
        return IPC_INVALID_ARGUMENT;
    }
    status = ipc_send_claim(endpoint, &payload);
    if (status != IPC_OK) {
        return status;
    }
    memcpy(payload, data, len);
    return ipc_send_commit(endpoint, len);
}

int ipc_try_recv(ipc_endpoint *endpoint, void *buffer, uint32_t capacity, uint32_t *len)
{
    const uint8_t *payload = NULL;
    uint32_t length = 0;
    int status;

    if (len != NULL) {
        *len = 0;
    }
    if (endpoint == NULL || buffer == NULL || len == NULL) {
        return IPC_INVALID_ARGUMENT;
    }
    status = ipc_recv_peek(endpoint, &payload, &length);
    if (status != IPC_OK) {
        return status;
    }
    if (length > capacity) {
        ipc_recv_unpeek(endpoint);
        return IPC_INVALID_ARGUMENT;
    }
    /* 複製大小只使用 peek 已驗證的區域值，不再次讀取 slot.length。 */
    memcpy(buffer, payload, length);
    status = ipc_recv_release(endpoint);
    if (status == IPC_OK) {
        *len = length;
    }
    return status;
}
