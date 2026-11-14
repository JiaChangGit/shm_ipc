#include "internal.h"
#include "selftest.h"

#include <stddef.h>
#include <stdint.h>
#include <string.h>

enum { IMAGE_BYTES = IPC_HEADER_SIZE + 8U * 128U, PREFIX_BYTES = 5 };

static void require_status(int status)
{
    if (status < IPC_OK || status > IPC_PEER_LOST) __builtin_trap();
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    _Alignas(64) uint8_t image[IMAGE_BYTES];
    uint8_t guarded[80];
    const uint8_t send_data[64] = {0};
    ipc_endpoint *producer = NULL;
    ipc_endpoint *consumer = NULL;
    uint32_t state = 0;
    for (size_t i = 0; i < 4U && i < size; ++i) state |= (uint32_t)data[i] << (8U * i);
    const bool after_attach = size >= PREFIX_BYTES && (data[4] & 1U) != 0;
    const size_t overlay_size = size > PREFIX_BYTES
        ? (size - PREFIX_BYTES < sizeof(image) ? size - PREFIX_BYTES : sizeof(image)) : 0;
    if (ipc_corrupt_image_init(image, sizeof(image)) != IPC_OK) __builtin_trap();
    if (!after_attach && overlay_size != 0) memcpy(image, data + PREFIX_BYTES, overlay_size);
    const int producer_status = ipc_endpoint_open_mem(image, sizeof(image), ipc_corrupt_generation,
                                                      IPC_ROLE_PRODUCER, NULL, &producer);
    const int consumer_status = ipc_endpoint_open_mem(image, sizeof(image), ipc_corrupt_generation,
                                                      IPC_ROLE_CONSUMER, NULL, &consumer);
    require_status(producer_status);
    require_status(consumer_status);
    if ((producer_status == IPC_OK) != (producer != NULL) ||
        (consumer_status == IPC_OK) != (consumer != NULL)) __builtin_trap();
    if (after_attach && overlay_size != 0) memcpy(image, data + PREFIX_BYTES, overlay_size);
    atomic_store_explicit(&((ipc_header *)image)->lifecycle_state, state, memory_order_release);
    memset(guarded, 0xa5, sizeof(guarded));
    for (unsigned i = 0; i < 32U; ++i) {
        if (consumer != NULL) {
            uint32_t length = 0;
            require_status(ipc_try_recv(consumer, guarded + 8U, 64, &length));
            if (length > 64U) __builtin_trap();
        }
    }
    for (unsigned i = 0; i < 32U; ++i) {
        if (producer != NULL) require_status(ipc_try_send(producer, send_data, 64));
    }
    for (unsigned i = 0; i < 8U; ++i) {
        if (guarded[i] != 0xa5U || guarded[72U+i] != 0xa5U) __builtin_trap();
    }
    ipc_endpoint_close(consumer);
    ipc_endpoint_close(producer);
    return 0;
}
