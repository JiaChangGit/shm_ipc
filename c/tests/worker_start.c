#include "runtime.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>

#define CHECK(expression) do { \
    if (!(expression)) { \
        fprintf(stderr, "FAIL worker_start case=%s line=%d expression=%s errno=%d\n", \
                name, __LINE__, #expression, errno); \
        goto cleanup; \
    } \
} while (0)

static void close_fd(int *fd)
{
    if (*fd >= 0) { (void)ipc_sys_close(*fd); *fd = -1; }
}

static int receive_bounded(int fd, ipc_ctrl_frame *frame)
{
    struct pollfd event = {.fd=fd, .events=POLLIN | POLLRDHUP};
    if (ipc_sys_poll(&event, 1, 2000) <= 0) return -1;
    return ipc_ctrl_recv(fd, frame, MSG_DONTWAIT);
}

static int run_case(const char *name, const char *directory, ipc_runtime_role role,
                     uint32_t state, uint32_t type, uint32_t code, uint64_t arg,
                     int expected_exit)
{
    int sockets[2] = {-1, -1};
    int socket_duplicate = -1, memory_duplicate = -1;
    ipc_session *session = NULL;
    pid_t child = 0;
    bool reaped = false;
    int status = 0;
    int result = 1;
    ipc_ctrl_frame frame;
    ipc_run_options options = {0};
    options.config = (ipc_config){.capacity=2, .max_payload=64, .notify_mode=IPC_NOTIFY_ALWAYS};
    options.wait = (ipc_wait_opts){.wait_slice_ms=50, .control_fd=-1};
    options.out_dir = directory;
    options.role = role;
    options.messages = 1;
    options.batch = 1;
    options.seed = 1;
    options.op_timeout_ns = UINT64_C(1000000000);
    options.cpu_producer = -1;
    options.cpu_consumer = -1;
    options.producer_delay_every = 1;
    options.consumer_delay_every = 1;
    options.parent_pid = ipc_sys_getpid();

    CHECK(ipc_session_create(&options.config, &session) == IPC_OK);
    CHECK(ipc_session_get_generation(session, options.generation) == IPC_OK);
    CHECK(ipc_sys_socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sockets) == 0);
    socket_duplicate = ipc_sys_fcntl(sockets[1], F_DUPFD_CLOEXEC, 10);
    memory_duplicate = ipc_sys_fcntl(ipc_session_memfd(session), F_DUPFD_CLOEXEC, 10);
    CHECK(socket_duplicate >= 10 && memory_duplicate >= 10);
    child = ipc_sys_fork();
    CHECK(child >= 0);
    if (child == 0) {
        /* 此測試直接進 worker，刻意固定 ATTACHED 與 START 間的狀態轉移。 */
        ipc_sys_set_crash(0);
        ipc_sys_reset_count();
        close_fd(&sockets[0]);
        close_fd(&sockets[1]);
        ipc_session_destroy(session);
        if (ipc_sys_dup2(socket_duplicate, 3) < 0 || ipc_sys_dup2(memory_duplicate, 4) < 0)
            ipc_sys_exit(99);
        close_fd(&socket_duplicate);
        close_fd(&memory_duplicate);
        ipc_sys_exit(ipc_worker_run(&options));
    }
    close_fd(&sockets[1]);
    close_fd(&socket_duplicate);
    close_fd(&memory_duplicate);
    CHECK(receive_bounded(sockets[0], &frame) == 1);
    CHECK(frame.type == IPC_CTRL_ATTACHED && frame.code == 0 && frame.arg == 0);
    ipc_session_set_state(session, state);
    CHECK(ipc_ctrl_send(sockets[0], type, code, arg) == 0);
    CHECK(receive_bounded(sockets[0], &frame) == 1);
    if (expected_exit == 0) {
        CHECK(frame.type == (role == IPC_RUN_PRODUCER ? IPC_CTRL_PRODUCER_DONE : IPC_CTRL_CONSUMER_DONE));
        CHECK(frame.code == 0 && frame.arg == 0);
    } else {
        CHECK(frame.type == IPC_CTRL_FATAL && frame.code == IPC_PROTOCOL_ERROR && frame.arg == 0);
    }
    CHECK(receive_bounded(sockets[0], &frame) == 0);
    {
        const uint64_t deadline = ipc_now_ns() + UINT64_C(2000000000);
        for (;;) {
            const pid_t waited = ipc_sys_wait4(child, &status, WNOHANG, NULL);
            CHECK(waited >= 0);
            if (waited == child) { reaped = true; break; }
            const uint64_t now = ipc_now_ns();
            CHECK(now != 0 && now < deadline);
            CHECK(ipc_sys_poll(NULL, 0, 1) == 0);
        }
    }
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == expected_exit);
    printf("PASS worker_start case=%s exit=%d\n", name, expected_exit);
    result = 0;
cleanup:
    if (child > 0 && !reaped) {
        (void)ipc_sys_kill(child, SIGKILL);
        (void)ipc_sys_wait4(child, &status, 0, NULL);
    }
    close_fd(&sockets[0]);
    close_fd(&sockets[1]);
    close_fd(&socket_duplicate);
    close_fd(&memory_duplicate);
    ipc_session_destroy(session);
    return result;
}

int main(int argc, char **argv)
{
    if (argc != 2) {
        fprintf(stderr, "Usage: ipc-worker-start OUTPUT_DIRECTORY\n");
        return 1;
    }
    if (run_case("consumer_draining", argv[1], IPC_RUN_CONSUMER, IPC_STATE_DRAINING,
                  IPC_CTRL_START, 0, 0, 0) != 0
        || run_case("producer_stopping", argv[1], IPC_RUN_PRODUCER, IPC_STATE_STOPPING,
                     IPC_CTRL_START, 0, 0, 0) != 0
        || run_case("bad_type", argv[1], IPC_RUN_CONSUMER, IPC_STATE_RUNNING,
                     IPC_CTRL_ATTACHED, 0, 0, 4) != 0
        || run_case("bad_code", argv[1], IPC_RUN_CONSUMER, IPC_STATE_RUNNING,
                     IPC_CTRL_START, 1, 0, 4) != 0
        || run_case("bad_arg", argv[1], IPC_RUN_CONSUMER, IPC_STATE_RUNNING,
                     IPC_CTRL_START, 0, 1, 4) != 0
        || run_case("still_ready", argv[1], IPC_RUN_CONSUMER, IPC_STATE_READY,
                     IPC_CTRL_START, 0, 0, 4) != 0
        || run_case("producer_draining", argv[1], IPC_RUN_PRODUCER, IPC_STATE_DRAINING,
                     IPC_CTRL_START, 0, 0, 4) != 0) return 1;
    return 0;
}
