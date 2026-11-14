#include "internal.h"
#include "selftest.h"

#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { IMAGE_BYTES = IPC_HEADER_SIZE + 8U * 128U };

static int save(const char *directory, const char *name, uint32_t state,
                bool after_attach, const uint8_t image[IMAGE_BYTES])
{
    const size_t size = strlen(directory) + strlen(name) + 2U;
    char *path = malloc(size);
    if (path == NULL) return -1;
    (void)snprintf(path, size, "%s/%s", directory, name);
    FILE *stream = fopen(path, "wbxe");
    free(path);
    if (stream == NULL) return -1;
    const uint8_t prefix[5] = {(uint8_t)state, (uint8_t)(state >> 8U),
        (uint8_t)(state >> 16U), (uint8_t)(state >> 24U), after_attach ? 1U : 0U};
    int result = fwrite(prefix, 1, sizeof(prefix), stream) == sizeof(prefix)
        && fwrite(image, 1, IMAGE_BYTES, stream) == IMAGE_BYTES ? 0 : -1;
    if (fclose(stream) != 0) result = -1;
    return result;
}

int main(int argc, char **argv)
{
    _Alignas(64) uint8_t original[IMAGE_BYTES];
    _Alignas(64) uint8_t image[IMAGE_BYTES];
    uint64_t random_state = 1;
    if (argc != 2 || ipc_corrupt_image_init(original, sizeof(original)) != IPC_OK) {
        fprintf(stderr, "Usage: ipc-fuzz-corpus OUTPUT_DIRECTORY\n");
        return 1;
    }
    if (ipc_sys_mkdir(argv[1], 0700) != 0 && errno != EEXIST) {
        perror("ERROR corpus directory");
        return 1;
    }
    for (uint32_t state = 0; state < 8U; ++state) {
        char name[64];
        (void)snprintf(name, sizeof(name), "valid-state-%" PRIu32, state);
        if (save(argv[1], name, state, false, original) != 0) goto failed;
    }
    for (uint32_t iteration = 0; iteration < 64U; ++iteration) {
        char name[64];
        const bool after_attach = (iteration & 1U) != 0;
        memcpy(image, original, sizeof(image));
        if (after_attach) {
            /* 對齊 U13 在 attach 後、mutate 前設 RUNNING 的影像。 */
            atomic_store_explicit(&((ipc_header *)image)->lifecycle_state, IPC_STATE_RUNNING,
                                  memory_order_release);
            atomic_store_explicit(&((ipc_header *)image)->producer_attached, 1, memory_order_relaxed);
            atomic_store_explicit(&((ipc_header *)image)->consumer_attached, 1, memory_order_relaxed);
        }
        ipc_corrupt_mutate(image, sizeof(image), &random_state);
        (void)snprintf(name, sizeof(name), "u13-seed1-%02" PRIu32 "-%s", iteration,
                       after_attach ? "after" : "before");
        const uint32_t operation_state = after_attach
            ? atomic_load_explicit(&((ipc_header *)image)->lifecycle_state, memory_order_relaxed)
            : IPC_STATE_RUNNING;
        if (save(argv[1], name, operation_state, after_attach, image) != 0) goto failed;
    }
    puts("PASS corpus files=72 image_bytes=5120 prefix_bytes=5 source=U13 seed=1 mutations=64");
    return 0;
failed:
    perror("ERROR corpus write (use a fresh directory)");
    return 1;
}
