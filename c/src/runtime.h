#ifndef IPC_RUNTIME_H
#define IPC_RUNTIME_H

#include "internal.h"
#include <stdio.h>

typedef enum ipc_runtime_role {
    IPC_RUN_CONTROLLER = 0, IPC_RUN_PRODUCER = 1, IPC_RUN_CONSUMER = 2
} ipc_runtime_role;

typedef struct ipc_run_options {
    ipc_config config;
    ipc_wait_opts wait;
    const char *out_dir;
    const char *producer_exe;
    const char *consumer_exe;
    bool lease, perf, varlen, latency, duration_mode;
    uint64_t messages, duration_ns, warmup_ns, seed;
    uint32_t batch, sessions, initial_epoch;
    uint64_t rate, burst, burst_gap_us;
    uint64_t producer_delay_us, producer_delay_every;
    uint64_t consumer_delay_us, consumer_delay_every;
    uint64_t op_timeout_ns, watchdog_ns;
    int cpu_producer, cpu_consumer;
    uint32_t producer_pre_wait_ms, consumer_pre_wait_ms;
    uint64_t producer_start_delay_ms, consumer_start_delay_ms;
    bool crash_enabled;
    ipc_runtime_role crash_role;
    char crash_point[32];
    uint64_t crash_n;
    bool syscall_crash_enabled;
    ipc_runtime_role syscall_crash_role;
    uint64_t syscall_crash_n;
    ipc_runtime_role role;
    uint8_t generation[16];
    pid_t parent_pid;
    uint32_t session_index;
    int original_argc;
    char **original_argv;
} ipc_run_options;

enum { IPC_CTRL_ATTACHED=1, IPC_CTRL_START=2, IPC_CTRL_PRODUCER_DONE=3,
       IPC_CTRL_CONSUMER_DONE=4, IPC_CTRL_FATAL=5 };
typedef struct ipc_ctrl_frame { uint32_t type, code; uint64_t arg; } ipc_ctrl_frame;

/* recv：1 為完整 frame，0 為 EOF，-1 為系統或協定錯誤。 */
int ipc_ctrl_send(int fd, uint32_t type, uint32_t code, uint64_t arg);
int ipc_ctrl_recv(int fd, ipc_ctrl_frame *frame, int flags);
uint64_t ipc_now_ns(void);
int ipc_sleep_ns(uint64_t duration_ns);
void ipc_json_string(FILE *stream, const char *text);
const char *ipc_status_name(int status);
int ipc_controller_run(const ipc_run_options *options);
int ipc_worker_run(const ipc_run_options *options);
int ipc_runtime_cli(int argc, char **argv, bool worker);

#endif
