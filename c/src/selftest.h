#ifndef IPC_SELFTEST_H
#define IPC_SELFTEST_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

void ipc_put_le64(uint8_t *target, uint64_t value);
uint32_t ipc_pattern_length(uint64_t seed, uint64_t seq, uint32_t maximum, bool varlen);
uint32_t ipc_pattern_fill(uint8_t *buffer, uint64_t seed, uint64_t seq,
                          uint32_t maximum, bool varlen);
uint32_t ipc_histogram_index(uint64_t value);
extern const uint8_t ipc_corrupt_generation[16];
int ipc_corrupt_image_init(void *image, size_t size);
void ipc_corrupt_mutate(uint8_t *image, size_t size, uint64_t *random_state);

int ipc_selftest_pattern(uint64_t seed, uint64_t seq, uint32_t max_payload, bool varlen);
int ipc_selftest_corrupt(uint64_t seed, uint64_t iters);
int ipc_selftest_vectors(void);
int ipc_selftest_spin(void);

#endif
