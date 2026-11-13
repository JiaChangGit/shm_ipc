#ifndef IPC_PROBE_H
#define IPC_PROBE_H

#include <stdbool.h>

int ipc_probe(bool json);
int ipc_probe_child(int fd, int channel);

#endif
