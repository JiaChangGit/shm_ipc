#ifndef IPC_SELFTEST_H
#define IPC_SELFTEST_H

#include <stdbool.h>
#include <stdint.h>

int ipc_selftest_pattern(uint64_t seed, uint64_t seq, uint32_t max_payload, bool varlen);
int ipc_selftest_corrupt(uint64_t seed, uint64_t iters);
int ipc_selftest_vectors(void);
int ipc_selftest_spin(void);

#endif
