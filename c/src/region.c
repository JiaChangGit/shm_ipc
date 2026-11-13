#include "internal.h"

#include <fcntl.h>
#include <string.h>
#include <sys/mman.h>

int ipc_region_open_fd(int fd, const uint8_t generation[16], struct ipc_region *out)
{
    struct stat status;
    int seals;
    void *header = MAP_FAILED;
    void *mapping = MAP_FAILED;
    struct ipc_region validated;
    int result = IPC_SYSTEM_ERROR;
    if (out == NULL || generation == NULL || fd < 0) {
        return IPC_INVALID_ARGUMENT;
    }
    memset(out, 0, sizeof(*out));
    seals = ipc_sys_fcntl(fd, F_GET_SEALS, 0);
    if (seals < 0 || (seals & (F_SEAL_SHRINK | F_SEAL_GROW)) != (F_SEAL_SHRINK | F_SEAL_GROW) ||
        (seals & F_SEAL_WRITE) != 0) {
        result = IPC_ABI_MISMATCH;
        goto cleanup;
    }
    if (ipc_sys_fstat(fd, &status) != 0) {
        goto cleanup;
    }
    if (status.st_size < (off_t)IPC_HEADER_SIZE || (uint64_t)status.st_size > SIZE_MAX) {
        result = IPC_ABI_MISMATCH;
        goto cleanup;
    }
    header = ipc_sys_mmap(NULL, IPC_HEADER_SIZE, PROT_READ | PROT_WRITE,
                          MAP_SHARED | MAP_POPULATE, fd, 0);
    if (header == MAP_FAILED) {
        goto cleanup;
    }
    result = ipc_layout_validate(header, (size_t)status.st_size, generation, &validated);
    if (result != IPC_OK) {
        goto cleanup;
    }
    mapping = ipc_sys_mmap(NULL, (size_t)status.st_size, PROT_READ | PROT_WRITE,
                           MAP_SHARED | MAP_POPULATE, fd, 0);
    if (mapping == MAP_FAILED) {
        result = IPC_SYSTEM_ERROR;
        goto cleanup;
    }
    *out = validated;
    out->base = mapping;
    out->size = (size_t)status.st_size;
    out->owns_mapping = true;
    mapping = MAP_FAILED;
    result = IPC_OK;
cleanup:
    if (mapping != MAP_FAILED) {
        (void)ipc_sys_munmap(mapping, (size_t)status.st_size);
    }
    if (header != MAP_FAILED) {
        (void)ipc_sys_munmap(header, IPC_HEADER_SIZE);
    }
    return result;
}

int ipc_region_open_mem(void *base, size_t size, const uint8_t generation[16], struct ipc_region *out)
{
    struct ipc_region validated;
    int result;
    if (out == NULL || generation == NULL || base == NULL) {
        return IPC_INVALID_ARGUMENT;
    }
    memset(out, 0, sizeof(*out));
    result = ipc_layout_validate(base, size, generation, &validated);
    if (result != IPC_OK) {
        return result;
    }
    *out = validated;
    out->base = base;
    out->size = size;
    out->owns_mapping = false;
    return IPC_OK;
}

void ipc_region_close(struct ipc_region *region)
{
    if (region == NULL) {
        return;
    }
    if (region->owns_mapping && region->base != NULL) {
        (void)ipc_sys_munmap(region->base, region->size);
    }
    memset(region, 0, sizeof(*region));
}
