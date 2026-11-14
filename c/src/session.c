#include "internal.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

int ipc_session_create(const ipc_config *cfg, ipc_session **out)
{
    ipc_session *session = NULL;
    uint32_t stride = 0;
    size_t size = 0;
    size_t generated = 0;
    int result;
    if (out == NULL) {
        return IPC_INVALID_ARGUMENT;
    }
    *out = NULL;
    result = ipc_layout_size(cfg, &stride, &size);
    if (result != IPC_OK) {
        return result;
    }
    session = calloc(1, sizeof(*session));
    if (session == NULL) {
        return IPC_SYSTEM_ERROR;
    }
    session->fd = -1;
    session->size = size;
    session->fd = ipc_sys_memfd_create("shm-ipc", MFD_CLOEXEC | MFD_ALLOW_SEALING);
    if (session->fd < 0) {
        result = IPC_SYSTEM_ERROR;
        goto cleanup;
    }
    if (ipc_sys_ftruncate(session->fd, (off_t)size) != 0 ||
        ipc_sys_posix_fallocate(session->fd, 0, (off_t)size) != 0 ||
        ipc_sys_fcntl(session->fd, F_ADD_SEALS, F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_SEAL) != 0) {
        result = IPC_SYSTEM_ERROR;
        goto cleanup;
    }
    session->base = ipc_sys_mmap(NULL, size, PROT_READ | PROT_WRITE,
                                 MAP_SHARED | MAP_POPULATE, session->fd, 0);
    if (session->base == MAP_FAILED) {
        session->base = NULL;
        result = IPC_SYSTEM_ERROR;
        goto cleanup;
    }
    while (generated < sizeof(session->generation)) {
        ssize_t count = ipc_sys_getrandom(session->generation + generated,
                                         sizeof(session->generation) - generated, 0);
        if (count < 0 && errno == EINTR) {
            continue;
        }
        if (count <= 0) {
            result = IPC_SYSTEM_ERROR;
            goto cleanup;
        }
        generated += (size_t)count;
    }
    result = ipc_region_initialize(session->base, size, cfg, session->generation);
    if (result != IPC_OK) {
        goto cleanup;
    }
    *out = session;
    return IPC_OK;
cleanup:
    ipc_session_destroy(session);
    return result;
}

int ipc_session_memfd(const ipc_session *session)
{
    return session == NULL ? -1 : session->fd;
}

int ipc_session_get_generation(const ipc_session *session, uint8_t generation[16])
{
    if (session == NULL || generation == NULL) {
        return IPC_INVALID_ARGUMENT;
    }
    memcpy(generation, session->generation, sizeof(session->generation));
    return IPC_OK;
}

void ipc_session_set_state(ipc_session *session, uint32_t state)
{
    if (session != NULL && session->base != NULL) {
        ipc_header *header = session->base;
        atomic_store_explicit(&header->lifecycle_state, state, memory_order_release);
        (void)atomic_fetch_add_explicit(&header->not_empty_epoch, 1U, memory_order_release);
        (void)atomic_fetch_add_explicit(&header->not_full_epoch, 1U, memory_order_release);
        (void)ipc_sys_futex_wake(&header->not_empty_epoch, INT_MAX);
        (void)ipc_sys_futex_wake(&header->not_full_epoch, INT_MAX);
    }
}

int ipc_session_abort(ipc_session *session, uint32_t reason)
{
    ipc_header *header;
    if (session == NULL || session->base == NULL) {
        return IPC_INVALID_ARGUMENT;
    }
    header = session->base;
    atomic_store_explicit(&header->abort_reason, reason, memory_order_relaxed);
    ipc_session_set_state(session, IPC_STATE_ABORTED);
    return IPC_OK;
}

void ipc_session_destroy(ipc_session *session)
{
    if (session == NULL) {
        return;
    }
    if (session->base != NULL) {
        (void)ipc_sys_munmap(session->base, session->size);
        session->base = NULL;
    }
    if (session->fd >= 0) {
        (void)ipc_sys_close(session->fd);
        session->fd = -1;
    }
    free(session);
}
