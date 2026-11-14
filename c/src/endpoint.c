#include "internal.h"

#include <stdlib.h>

static int endpoint_open(bool from_fd, int fd, void *base, size_t size,
                         const uint8_t generation[16], ipc_role role,
                         const ipc_wait_opts *opts, ipc_endpoint **out)
{
    ipc_endpoint *endpoint = NULL;
    ipc_header *header;
    _Atomic uint32_t *attached;
    uint32_t expected = 0;
    int status = IPC_INVALID_ARGUMENT;

    if (out == NULL) {
        return IPC_INVALID_ARGUMENT;
    }
    *out = NULL;
    if (generation == NULL ||
        (role != IPC_ROLE_PRODUCER && role != IPC_ROLE_CONSUMER) ||
        (from_fd && fd < 0) || (opts != NULL && opts->control_fd < -1)) {
        return IPC_INVALID_ARGUMENT;
    }

    endpoint = calloc(1, sizeof(*endpoint));
    if (endpoint == NULL) {
        status = IPC_SYSTEM_ERROR;
        goto cleanup;
    }
    if (from_fd) {
        status = ipc_region_open_fd(fd, generation, &endpoint->region);
    } else {
        status = ipc_region_open_mem(base, size, generation, &endpoint->region);
    }
    if (status != IPC_OK) {
        goto cleanup;
    }

    header = endpoint->region.base;
    endpoint->role = role;
    endpoint->opts = opts != NULL ? *opts : (ipc_wait_opts){
        .spin_limit = 0, .wait_slice_ms = 50, .control_fd = -1
    };
    if (endpoint->opts.wait_slice_ms == 0) {
        endpoint->opts.wait_slice_ms = 50;
    }
    ipc_wait_initialize(endpoint);
    endpoint->tail_local = endpoint->region.config.initial_position;
    endpoint->head_local = endpoint->region.config.initial_position;
    endpoint->head = &header->head;
    endpoint->tail = &header->tail;
    endpoint->state = &header->lifecycle_state;
    endpoint->ne_epoch = &header->not_empty_epoch;
    endpoint->nf_epoch = &header->not_full_epoch;
    endpoint->ne_waiters = &header->not_empty_waiters;
    endpoint->nf_waiters = &header->not_full_waiters;

    attached = role == IPC_ROLE_PRODUCER ? &header->producer_attached :
                                         &header->consumer_attached;
    if (!atomic_compare_exchange_strong_explicit(attached, &expected, 1,
                                                 memory_order_acq_rel,
                                                 memory_order_acquire)) {
        status = IPC_INVALID_STATE;
        goto cleanup;
    }

    *out = endpoint;
    return IPC_OK;

cleanup:
    if (endpoint != NULL) {
        ipc_region_close(&endpoint->region);
        free(endpoint);
    }
    return status;
}

int ipc_endpoint_open_fd(int memfd, const uint8_t generation[16], ipc_role role,
                         const ipc_wait_opts *opts, ipc_endpoint **out)
{
    return endpoint_open(true, memfd, NULL, 0, generation, role, opts, out);
}

int ipc_endpoint_open_mem(void *base, size_t size, const uint8_t generation[16],
                          ipc_role role, const ipc_wait_opts *opts,
                          ipc_endpoint **out)
{
    return endpoint_open(false, -1, base, size, generation, role, opts, out);
}

void ipc_endpoint_close(ipc_endpoint *endpoint)
{
    if (endpoint == NULL) {
        return;
    }
    /* Role 屬於整個 generation；關閉一端不會允許另一個程序重附著同一角色。 */
    ipc_region_close(&endpoint->region);
    free(endpoint);
}
