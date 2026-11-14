#include "runtime.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>

typedef struct worker_process {
    pid_t pid;
    int fd;
    const char *exe;
    bool attached, done, eof, reaped;
    int status;
    struct rusage usage;
} worker_process;

typedef struct session_result {
    uint32_t index, abort_reason, stride;
    size_t size;
    uint64_t head, tail, wall_ns;
    worker_process workers[2];
} session_result;

static volatile sig_atomic_t interrupted = 0;

static void controller_signal(int signal_number)
{
    (void)signal_number;
    interrupted = 1;
}

static int make_directory(const char *path)
{
    char *copy = strdup(path);
    int result = -1;
    if (copy == NULL) return -1;
    for (char *cursor = copy + 1; *cursor != '\0'; ++cursor) {
        if (*cursor != '/') continue;
        *cursor = '\0';
        if (ipc_sys_mkdir(copy, 0700) != 0 && errno != EEXIST) goto cleanup;
        *cursor = '/';
    }
    if (ipc_sys_mkdir(copy, 0700) != 0 && errno != EEXIST) goto cleanup;
    result = 0;
cleanup:
    free(copy);
    return result;
}

static char *output_path(const char *directory, const char *name)
{
    size_t length = strlen(directory) + strlen(name) + 2U;
    char *path = malloc(length);
    if (path != NULL) (void)snprintf(path, length, "%s/%s", directory, name);
    return path;
}

static int write_live(const ipc_run_options *options, pid_t parent,
                      const worker_process workers[2])
{
    char *path = output_path(options->out_dir, "live.json");
    char *temporary = output_path(options->out_dir, "live.json.tmp");
    FILE *stream = NULL;
    int result = -1;
    if (path == NULL || temporary == NULL) goto cleanup;
    stream = fopen(temporary, "we");
    if (stream == NULL) goto cleanup;
    if (fprintf(stream, "{\"controller_pid\":%ld,\"producer_pid\":%ld,\"consumer_pid\":%ld}\n",
                (long)parent, (long)workers[0].pid, (long)workers[1].pid) < 0) goto cleanup;
    if (fclose(stream) != 0) { stream = NULL; goto cleanup; }
    stream = NULL;
    if (ipc_sys_rename(temporary, path) != 0) goto cleanup;
    result = 0;
cleanup:
    if (stream != NULL) (void)fclose(stream);
    free(path);
    free(temporary);
    return result;
}

static void close_descriptor(int *fd)
{
    if (*fd >= 0) { (void)ipc_sys_close(*fd); *fd = -1; }
}

static int spawn_worker(const ipc_run_options *options, ipc_session *session,
                        uint32_t index, unsigned int role, pid_t parent,
                        worker_process *worker)
{
    int sockets[2] = {-1, -1};
    int socket_duplicate = -1, memory_duplicate = -1;
    char generation[33], parent_text[32], index_text[32];
    char **arguments = NULL;
    int result = -1;
    const char *role_name = role == 0U ? "producer" : "consumer";
    const char *exe = role == 0U ? options->producer_exe : options->consumer_exe;
    size_t argument_count = (size_t)options->original_argc + 10U;
    if (exe == NULL) exe = "/proc/self/exe";
    worker->exe = exe;
    arguments = calloc(argument_count, sizeof(*arguments));
    if (arguments == NULL) goto cleanup;
    for (size_t i = 0; i < 16U; ++i)
        (void)snprintf(generation + 2U * i, 3U, "%02x", (unsigned int)session->generation[i]);
    (void)snprintf(parent_text, sizeof(parent_text), "%ld", (long)parent);
    (void)snprintf(index_text, sizeof(index_text), "%" PRIu32, index);
    arguments[0] = (char *)exe;
    arguments[1] = "worker";
    arguments[2] = "--role";
    arguments[3] = (char *)role_name;
    arguments[4] = "--generation";
    arguments[5] = generation;
    arguments[6] = "--parent-pid";
    arguments[7] = parent_text;
    arguments[8] = "--session-index";
    arguments[9] = index_text;
    for (int i = 2; i < options->original_argc; ++i)
        arguments[(size_t)i + 8U] = options->original_argv[i];
    if (ipc_sys_socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sockets) != 0) goto cleanup;
    socket_duplicate = ipc_sys_fcntl(sockets[1], F_DUPFD_CLOEXEC, 10);
    memory_duplicate = ipc_sys_fcntl(ipc_session_memfd(session), F_DUPFD_CLOEXEC, 10);
    if (socket_duplicate < 0 || memory_duplicate < 0) goto cleanup;
    worker->pid = ipc_sys_fork();
    if (worker->pid < 0) { worker->pid = 0; goto cleanup; }
    if (worker->pid == 0) {
        /* 子 process 的正式計數從 exec 後開始；Controller 的注入不能流入這裡。 */
        ipc_sys_set_crash(0);
        ipc_sys_reset_count();
        if (ipc_sys_dup2(socket_duplicate, 3) < 0 || ipc_sys_dup2(memory_duplicate, 4) < 0)
            ipc_sys_exit(4);
        (void)ipc_sys_execv(exe, arguments);
        ipc_sys_exit(4);
    }
    worker->fd = sockets[0];
    sockets[0] = -1;
    result = 0;
cleanup:
    close_descriptor(&sockets[0]);
    close_descriptor(&sockets[1]);
    close_descriptor(&socket_duplicate);
    close_descriptor(&memory_duplicate);
    free(arguments);
    return result;
}

static bool crash_at(const ipc_run_options *options, uint32_t index, const char *point)
{
    return index == 0U && options->crash_enabled && options->crash_role == IPC_RUN_CONTROLLER
           && strcmp(options->crash_point, point) == 0;
}

static void controller_crash(const ipc_run_options *options)
{
    (void)ipc_sleep_ns(options->crash_n * UINT64_C(1000000));
    (void)ipc_sys_kill(ipc_sys_getpid(), SIGKILL);
    ipc_sys_exit(4);
}

static bool all_reaped(const worker_process workers[2])
{
    return (workers[0].pid == 0 || workers[0].reaped)
           && (workers[1].pid == 0 || workers[1].reaped);
}

/* socket EOF 只表示連線關閉；必須另以 wait4 確認 process 已退出。 */
static int reap_worker(worker_process *worker, bool block)
{
    pid_t result;
    if (worker->pid == 0 || worker->reaped) return 0;
    result = ipc_sys_wait4(worker->pid, &worker->status, block ? 0 : WNOHANG, &worker->usage);
    if (result < 0) return -1;
    if (result == worker->pid) worker->reaped = true;
    return 0;
}

static bool clean_exit(const worker_process *worker)
{
    return worker->reaped && WIFEXITED(worker->status) && WEXITSTATUS(worker->status) == 0;
}

static uint32_t receive_frames(worker_process *worker, unsigned int role, bool startup,
                               bool producer_done, bool *just_done)
{
    if (worker->fd < 0) return 0;
    for (;;) {
        ipc_ctrl_frame frame;
        int result = ipc_ctrl_recv(worker->fd, &frame, MSG_DONTWAIT);
        if (result < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) return 0;
            return errno == EPROTO ? 2U : 7U;
        }
        if (result == 0) {
            worker->eof = true;
            close_descriptor(&worker->fd);
            return worker->done ? 0U : 1U;
        }
        if (frame.type == IPC_CTRL_FATAL) return 2;
        if (frame.code != 0) return 2;
        if (startup) {
            if (frame.type != IPC_CTRL_ATTACHED || worker->attached) return 2;
            worker->attached = true;
        } else {
            uint32_t expected = role == 0U ? IPC_CTRL_PRODUCER_DONE : IPC_CTRL_CONSUMER_DONE;
            if (frame.type != expected || worker->done || (role == 1U && !producer_done)) return 2;
            worker->done = true;
            *just_done = true;
        }
    }
}

static int poll_workers(worker_process workers[2], int timeout_ms)
{
    struct pollfd descriptors[2];
    for (size_t i = 0; i < 2U; ++i)
        descriptors[i] = (struct pollfd){.fd=workers[i].fd, .events=POLLIN | POLLRDHUP};
    return ipc_sys_poll(descriptors, 2U, timeout_ms);
}

static void abort_workers(ipc_session *session, worker_process workers[2], uint32_t reason)
{
    uint64_t begin = ipc_now_ns();
    uint64_t deadline = begin + UINT64_C(2000000000);
    (void)ipc_session_abort(session, reason);
    while (!all_reaped(workers) && begin != 0) {
        uint64_t now = ipc_now_ns();
        if (now == 0 || now >= deadline) break;
        for (size_t i = 0; i < 2U; ++i) {
            ipc_ctrl_frame frame;
            if (workers[i].fd >= 0) {
                int received;
                do { received = ipc_ctrl_recv(workers[i].fd, &frame, MSG_DONTWAIT); }
                while (received > 0);
                if (received == 0 || (received < 0 && errno != EAGAIN && errno != EWOULDBLOCK))
                    close_descriptor(&workers[i].fd);
            }
            (void)reap_worker(&workers[i], false);
        }
        if (!all_reaped(workers)) (void)poll_workers(workers, 10);
    }
    for (size_t i = 0; i < 2U; ++i) {
        if (workers[i].pid > 0 && !workers[i].reaped)
            (void)ipc_sys_kill(workers[i].pid, SIGKILL);
    }
    for (size_t i = 0; i < 2U; ++i) {
        (void)reap_worker(&workers[i], true);
        close_descriptor(&workers[i].fd);
    }
}

static void run_session(const ipc_run_options *options, uint32_t index, pid_t parent,
                        session_result *result)
{
    ipc_session *session = NULL;
    ipc_header *header = NULL;
    uint64_t start = ipc_now_ns(), startup_deadline, running_start = 0, exit_deadline = 0;
    bool running = false, stopped = false, measured = false, stopping = false;
    worker_process *workers = result->workers;
    result->index = index;
    for (size_t i = 0; i < 2U; ++i) workers[i].fd = -1;
    if (index > 0U) ipc_sys_set_crash(0);
    if (start == 0) { result->abort_reason = 7; goto cleanup; }
    if (ipc_layout_size(&options->config, &result->stride, &result->size) != IPC_OK
        || ipc_session_create(&options->config, &session) != IPC_OK) {
        result->abort_reason = 7;
        goto cleanup;
    }
    header = session->base;
    atomic_store_explicit(&header->not_empty_epoch, options->initial_epoch, memory_order_relaxed);
    atomic_store_explicit(&header->not_full_epoch, options->initial_epoch, memory_order_relaxed);
    if (crash_at(options, index, "AFTER_CREATE")) controller_crash(options);
    for (unsigned int i = 0; i < 2U; ++i) {
        if (spawn_worker(options, session, index, i, parent, &workers[i]) != 0) {
            result->abort_reason = 7;
            goto cleanup;
        }
    }
    if (write_live(options, parent, workers) != 0) { result->abort_reason = 7; goto cleanup; }
    if (crash_at(options, index, "AFTER_SPAWN")) controller_crash(options);
    startup_deadline = ipc_now_ns() + UINT64_C(5000000000);
    while (true) {
        uint64_t now = ipc_now_ns();
        if (now == 0) { result->abort_reason = 7; break; }
        if (interrupted) { result->abort_reason = 5; break; }
        if (options->watchdog_ns != 0 && now - start >= options->watchdog_ns) {
            result->abort_reason = 4;
            break;
        }
        for (unsigned int i = 0; i < 2U; ++i) {
            bool just_done = false;
            uint32_t error = receive_frames(&workers[i], i, !running, workers[0].done, &just_done);
            if (error != 0) { result->abort_reason = error; break; }
            if (workers[i].eof) {
                if (reap_worker(&workers[i], false) != 0) { result->abort_reason = 7; break; }
                if (workers[i].reaped && !clean_exit(&workers[i])) { result->abort_reason = 1; break; }
            }
            if (just_done && i == 0U) {
                if (ipc_session_transition_checked(session, IPC_STATE_DRAINING) != IPC_OK) {
                    result->abort_reason = 7;
                    break;
                }
                if (crash_at(options, index, "DRAINING")) controller_crash(options);
            }
            if (just_done && i == 1U) {
                if (ipc_session_transition_checked(session, IPC_STATE_STOPPED) != IPC_OK) {
                    result->abort_reason = 7;
                    break;
                }
                stopped = true;
                exit_deadline = ipc_now_ns() + UINT64_C(5000000000);
            }
        }
        if (result->abort_reason != 0) break;
        if (!running && workers[0].attached && workers[1].attached) {
            if (crash_at(options, index, "AFTER_ATTACHED")) controller_crash(options);
            atomic_store_explicit(&header->bench_phase, options->duration_mode ? 0U : 1U,
                                  memory_order_relaxed);
            if (ipc_session_transition_checked(session, IPC_STATE_RUNNING) != IPC_OK) {
                result->abort_reason = 7;
                break;
            }
            running_start = ipc_now_ns();
            if (ipc_ctrl_send(workers[0].fd, IPC_CTRL_START, 0, 0) != 0
                || ipc_ctrl_send(workers[1].fd, IPC_CTRL_START, 0, 0) != 0) {
                result->abort_reason = 7;
                break;
            }
            running = true;
        }
        if (!running && now >= startup_deadline) { result->abort_reason = 3; break; }
        if (running && crash_at(options, index, "RUNNING")
            && now >= running_start && now - running_start >= options->crash_n * UINT64_C(1000000)) {
            (void)ipc_sys_kill(parent, SIGKILL);
            ipc_sys_exit(4);
        }
        if (running && options->duration_mode && now >= running_start) {
            uint64_t elapsed = now - running_start;
            if (!measured && elapsed >= options->warmup_ns) {
                atomic_store_explicit(&header->bench_phase, 1U, memory_order_relaxed);
                measured = true;
            }
            if (!stopping && elapsed >= options->warmup_ns + options->duration_ns) {
                atomic_store_explicit(&header->bench_phase, 2U, memory_order_relaxed);
                if (ipc_session_transition_checked(session, IPC_STATE_STOPPING) != IPC_OK) {
                    result->abort_reason = 7;
                    break;
                }
                stopping = true;
            }
        }
        if (stopped && all_reaped(workers) && workers[0].eof && workers[1].eof) break;
        if (stopped && now >= exit_deadline) { result->abort_reason = 6; break; }
        if (poll_workers(workers, 10) < 0) { result->abort_reason = 7; break; }
    }
cleanup:
    if (result->abort_reason != 0) abort_workers(session, workers, result->abort_reason);
    for (size_t i = 0; i < 2U; ++i) close_descriptor(&workers[i].fd);
    if (header != NULL) {
        result->head = atomic_load_explicit(&header->head, memory_order_acquire);
        result->tail = atomic_load_explicit(&header->tail, memory_order_acquire);
    }
    ipc_session_destroy(session);
    {
        uint64_t end = ipc_now_ns();
        result->wall_ns = start != 0 && end >= start ? end - start : 0;
    }
}

static void write_worker(FILE *stream, const worker_process *worker)
{
    int exit_code = worker->reaped && WIFEXITED(worker->status) ? WEXITSTATUS(worker->status) : 0;
    int signal_number = worker->reaped && WIFSIGNALED(worker->status) ? WTERMSIG(worker->status) : 0;
    const char *kind = worker->reaped ? (WIFEXITED(worker->status) ? "exit" : "signal") : "not_started";
    uint64_t utime = (uint64_t)worker->usage.ru_utime.tv_sec * UINT64_C(1000000)
                     + (uint64_t)worker->usage.ru_utime.tv_usec;
    uint64_t stime = (uint64_t)worker->usage.ru_stime.tv_sec * UINT64_C(1000000)
                     + (uint64_t)worker->usage.ru_stime.tv_usec;
    fprintf(stream, "{\"pid\":%ld,\"exe\":", (long)worker->pid);
    ipc_json_string(stream, worker->exe == NULL ? "" : worker->exe);
    fprintf(stream, ",\"exit_kind\":\"%s\",\"exit_code\":%d,\"signal\":%d,"
            "\"utime_us\":%" PRIu64 ",\"stime_us\":%" PRIu64 ",\"nvcsw\":%ld,"
            "\"nivcsw\":%ld,\"maxrss_kb\":%ld}", kind, exit_code, signal_number,
            utime, stime, worker->usage.ru_nvcsw, worker->usage.ru_nivcsw, worker->usage.ru_maxrss);
}

static int write_report(const ipc_run_options *options, const session_result *results,
                         int fds_start, int fds_end)
{
    char *path = output_path(options->out_dir, "controller.json");
    FILE *stream;
    int result;
    const char *notify = options->config.notify_mode == IPC_NOTIFY_POLL ? "poll"
                         : (options->config.notify_mode == IPC_NOTIFY_COND ? "cond" : "always");
    if (path == NULL) return -1;
    stream = fopen(path, "we");
    free(path);
    if (stream == NULL) return -1;
    fprintf(stream, "{\"engine\":\"c\",\"argv\":[");
    for (int i = 0; i < options->original_argc; ++i) {
        if (i != 0) fputc(',', stream);
        ipc_json_string(stream, options->original_argv[i]);
    }
    fprintf(stream, "],\"fds_at_start\":%d,\"fds_at_end\":%d,\"sys_calls\":%" PRIu64 ",\"sessions\":[",
            fds_start, fds_end, ipc_sys_count());
    for (uint32_t i = 0; i < options->sessions; ++i) {
        const session_result *session = &results[i];
        if (i != 0U) fputc(',', stream);
        fprintf(stream, "{\"index\":%" PRIu32 ",\"result\":\"%s\",\"abort_reason\":%" PRIu32
                ",\"capacity\":%" PRIu32 ",\"max_payload\":%" PRIu32 ",\"slot_stride\":%" PRIu32
                ",\"shm_bytes\":%zu,\"notify\":\"%s\",\"initial_position\":%" PRIu64
                ",\"head_final\":%" PRIu64 ",\"tail_final\":%" PRIu64 ",\"wall_ms\":%.3f,\"producer\":",
                session->index, session->abort_reason == 0U ? "OK" : "ABORTED", session->abort_reason,
                options->config.capacity, options->config.max_payload, session->stride, session->size,
                notify, options->config.initial_position, session->head, session->tail,
                (double)session->wall_ns / 1000000.0);
        write_worker(stream, &session->workers[0]);
        fputs(",\"consumer\":", stream);
        write_worker(stream, &session->workers[1]);
        fputc('}', stream);
    }
    fputs("]}\n", stream);
    result = ferror(stream) ? -1 : 0;
    if (fclose(stream) != 0) result = -1;
    return result;
}

int ipc_controller_run(const ipc_run_options *options)
{
    struct sigaction action = {0}, old_pipe, old_int, old_term;
    session_result *results = NULL;
    int fds_start, fds_end, exit_code = 0;
    pid_t parent;
    bool have_pipe = false, have_int = false, have_term = false;
    interrupted = 0;
    ipc_sys_set_crash(options->syscall_crash_enabled
                      && options->syscall_crash_role == IPC_RUN_CONTROLLER
                      ? options->syscall_crash_n : 0);
    action.sa_handler = SIG_IGN;
    (void)sigemptyset(&action.sa_mask);
    if (ipc_sys_sigaction(SIGPIPE, &action, &old_pipe) != 0) return 4;
    have_pipe = true;
    action.sa_handler = controller_signal;
    if (ipc_sys_sigaction(SIGINT, &action, &old_int) != 0) { exit_code = 4; goto cleanup; }
    have_int = true;
    if (ipc_sys_sigaction(SIGTERM, &action, &old_term) != 0) { exit_code = 4; goto cleanup; }
    have_term = true;
    fds_start = ipc_sys_count_fds();
    parent = ipc_sys_getpid();
    if (fds_start < 0 || make_directory(options->out_dir) != 0) { exit_code = 4; goto cleanup; }
    results = calloc(options->sessions, sizeof(*results));
    if (results == NULL) { exit_code = 4; goto cleanup; }
    for (uint32_t index = 0; index < options->sessions; ++index) {
        run_session(options, index, parent, &results[index]);
        if (results[index].abort_reason != 0U) exit_code = 2;
    }
    fds_end = ipc_sys_count_fds();
    if (fds_end < 0 || write_report(options, results, fds_start, fds_end) != 0) exit_code = 4;
    if (exit_code != 4)
        printf("RESULT status=%s sessions=%" PRIu32 " out=%s\n", exit_code == 0 ? "OK" : "ABORTED",
               options->sessions, options->out_dir);
cleanup:
    free(results);
    if (have_term) (void)ipc_sys_sigaction(SIGTERM, &old_term, NULL);
    if (have_int) (void)ipc_sys_sigaction(SIGINT, &old_int, NULL);
    if (have_pipe) (void)ipc_sys_sigaction(SIGPIPE, &old_pipe, NULL);
    return exit_code;
}
