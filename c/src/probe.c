#include "probe.h"
#include "ipc.h"
#include "ipc_sys.h"

#include <errno.h>
#include <fcntl.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/wait.h>

#define PROBE_OFFSET 0x400U
#define PROBE_32 UINT32_C(0x13572468)
#define PROBE_64 UINT64_C(0x1234567887654321)

typedef struct probe_page {
    _Atomic uint32_t value32;
    _Atomic uint64_t value64;
    _Atomic uint32_t futex_word;
} probe_page;

_Static_assert(PROBE_OFFSET + sizeof(probe_page) <= IPC_HEADER_SIZE, "probe page exceeds header padding");

typedef struct probe_result {
    bool memfd_seals;
    bool fork_exec_shared_atomic32;
    bool fork_exec_shared_atomic64;
    bool atomic32_lock_free;
    bool atomic64_lock_free;
    bool shared_futex_wait_wake;
    bool futex_eagain;
    bool futex_timeout;
    bool affinity;
    bool futex_waitv;
    int setup_status;
    int setup_errno;
    int seals_errno;
    int child_errno;
    int child_status;
    int wake_count;
    int eagain_errno;
    int timeout_errno;
    int affinity_errno;
    int waitv_errno;
} probe_result;

static int monotonic_ns(uint64_t *value)
{
    struct timespec now;
    if (ipc_sys_clock_gettime(CLOCK_MONOTONIC, &now) != 0) {
        return -1;
    }
    *value = (uint64_t)now.tv_sec * UINT64_C(1000000000) + (uint64_t)now.tv_nsec;
    return 0;
}

static bool receive_byte(int channel, char expected)
{
    struct pollfd event = {.fd = channel, .events = POLLIN, .revents = 0};
    char value = '\0';
    int ready = ipc_sys_poll(&event, 1, 2000);
    ssize_t received;
    if (ready < 0) {
        return false;
    }
    if (ready == 0) {
        errno = ETIMEDOUT;
        return false;
    }
    if (ready != 1 || (event.revents & POLLIN) == 0) {
        errno = (event.revents & POLLNVAL) != 0 ? EBADF : EPIPE;
        return false;
    }
    received = ipc_sys_recv(channel, &value, sizeof(value), 0);
    if (received < 0) {
        return false;
    }
    if (received != (ssize_t)sizeof(value) || value != expected) {
        errno = received == 0 ? EPIPE : EPROTO;
        return false;
    }
    return true;
}

static bool send_byte(int channel, char value)
{
    return ipc_sys_send(channel, &value, sizeof(value), MSG_NOSIGNAL) == (ssize_t)sizeof(value);
}

static bool clear_cloexec(int fd)
{
    int flags = ipc_sys_fcntl(fd, F_GETFD, 0);
    return flags >= 0 && ipc_sys_fcntl(fd, F_SETFD, (long)(flags & ~FD_CLOEXEC)) == 0;
}

int ipc_probe_child(int fd, int channel)
{
    void *mapping = MAP_FAILED;
    probe_page *page;
    uint64_t now = 0;
    uint64_t deadline = 0;
    int result = 1;
    int waited = -1;
    int seals;
    struct stat source;
    /* mmap 長度不會替我們驗證 backing file；先拒絕可能造成 SIGBUS 的短來源。 */
    if (ipc_sys_fstat(fd, &source) != 0 || source.st_size < (off_t)IPC_HEADER_SIZE) {
        goto cleanup;
    }
    seals = ipc_sys_fcntl(fd, F_GET_SEALS, 0);
    if (seals < 0 || (seals & (F_SEAL_SHRINK | F_SEAL_GROW)) !=
                      (F_SEAL_SHRINK | F_SEAL_GROW) || (seals & F_SEAL_WRITE) != 0) {
        goto cleanup;
    }
    mapping = ipc_sys_mmap(NULL, IPC_HEADER_SIZE, PROT_READ | PROT_WRITE,
                           MAP_SHARED | MAP_POPULATE, fd, 0);
    if (mapping == MAP_FAILED) {
        goto cleanup;
    }
    page = (probe_page *)((uint8_t *)mapping + PROBE_OFFSET);
    atomic_store_explicit(&page->value32, PROBE_32, memory_order_release);
    atomic_store_explicit(&page->value64, PROBE_64, memory_order_release);
    if (monotonic_ns(&now) != 0) {
        goto cleanup;
    }
    deadline = now + UINT64_C(1000000000);
    if (!send_byte(channel, 'R')) {
        goto cleanup;
    }
    /* 被 signal 打斷時沿用原期限，不把一次探測延長成無限等待。 */
    do {
        struct timespec remaining;
        uint64_t left;
        if (monotonic_ns(&now) != 0 || now >= deadline) {
            break;
        }
        left = deadline - now;
        remaining.tv_sec = (time_t)(left / UINT64_C(1000000000));
        remaining.tv_nsec = (long)(left % UINT64_C(1000000000));
        waited = ipc_sys_futex_wait(&page->futex_word, 0, &remaining);
    } while (waited < 0 && errno == EINTR);
    result = waited == 0 ? 0 : 1;
    if (!send_byte(channel, result == 0 ? 'W' : 'F')) {
        result = 1;
    }
cleanup:
    if (mapping != MAP_FAILED) {
        (void)ipc_sys_munmap(mapping, IPC_HEADER_SIZE);
    }
    (void)ipc_sys_close(fd);
    (void)ipc_sys_close(channel);
    return result;
}

static bool probe_affinity(int *error)
{
    cpu_set_t original;
    cpu_set_t selected;
    cpu_set_t actual;
    size_t cpu;
    bool valid = false;
    *error = 0;
    CPU_ZERO(&original);
    if (ipc_sys_sched_getaffinity(0, sizeof(original), &original) != 0) {
        *error = errno;
        return false;
    }
    for (cpu = 0; cpu < (size_t)CPU_SETSIZE; ++cpu) {
        if (CPU_ISSET_S(cpu, sizeof(original), &original)) {
            break;
        }
    }
    if (cpu == (size_t)CPU_SETSIZE) {
        *error = ENODEV;
        return false;
    }
    CPU_ZERO(&selected);
    CPU_SET_S(cpu, sizeof(selected), &selected);
    if (ipc_sys_sched_setaffinity(0, sizeof(selected), &selected) != 0) {
        *error = errno;
        return false;
    }
    CPU_ZERO(&actual);
    if (ipc_sys_sched_getaffinity(0, sizeof(actual), &actual) != 0) {
        *error = errno;
    } else {
        valid = CPU_COUNT(&actual) == 1 && CPU_ISSET_S(cpu, sizeof(actual), &actual);
        if (!valid) {
            *error = EINVAL;
        }
    }
    /* 即使中間驗證失敗，仍恢復呼叫前的 CPU 集合。 */
    if (ipc_sys_sched_setaffinity(0, sizeof(original), &original) != 0) {
        *error = errno;
        valid = false;
    }
    return valid;
}

static bool probe_fork_exec(int fd, probe_page *page, probe_result *result)
{
    int channels[2] = {-1, -1};
    pid_t child = -1;
    int status = 0;
    bool acknowledged = false;
    uint64_t now = 0;
    uint64_t deadline = 0;
    if (ipc_sys_socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK,
                           0, channels) != 0) {
        result->child_errno = errno;
        goto cleanup;
    }
    child = ipc_sys_fork();
    if (child < 0) {
        result->child_errno = errno;
        goto cleanup;
    }
    if (child == 0) {
        char fd_text[32];
        char channel_text[32];
        char *arguments[] = {"ipc-c", "probe-child", fd_text, channel_text, NULL};
        (void)ipc_sys_close(channels[0]);
        if (!clear_cloexec(fd) || !clear_cloexec(channels[1])) {
            (void)ipc_sys_close(channels[1]);
            return true;
        }
        (void)snprintf(fd_text, sizeof(fd_text), "%d", fd);
        (void)snprintf(channel_text, sizeof(channel_text), "%d", channels[1]);
        (void)ipc_sys_execv("/proc/self/exe", arguments);
        /* exec 失敗時回到 ipc_probe，再由 main 以失敗結束；不進入父程序流程。 */
        result->child_errno = errno;
        (void)ipc_sys_close(channels[1]);
        return true;
    }
    (void)ipc_sys_close(channels[1]);
    channels[1] = -1;
    if (!receive_byte(channels[0], 'R')) {
        result->child_errno = errno != 0 ? errno : EPROTO;
        goto cleanup;
    }
    result->fork_exec_shared_atomic32 =
        atomic_load_explicit(&page->value32, memory_order_acquire) == PROBE_32;
    result->fork_exec_shared_atomic64 =
        atomic_load_explicit(&page->value64, memory_order_acquire) == PROBE_64;
    if (monotonic_ns(&now) != 0) {
        result->child_errno = errno;
        goto cleanup;
    }
    deadline = now + UINT64_C(1000000000);
    /* WAKE 的回傳值必須為 1 才證明真的喚醒睡眠者；沒有用 sleep 猜時序。 */
    do {
        result->wake_count = ipc_sys_futex_wake(&page->futex_word, 1);
        if (result->wake_count < 0) {
            result->child_errno = errno;
        }
        if (result->wake_count != 0) {
            break;
        }
        (void)ipc_sys_sched_yield();
        if (monotonic_ns(&now) != 0) {
            result->child_errno = errno;
            break;
        }
    } while (now < deadline);
    acknowledged = receive_byte(channels[0], 'W');
cleanup:
    if (channels[0] >= 0) {
        (void)ipc_sys_close(channels[0]);
    }
    if (channels[1] >= 0) {
        (void)ipc_sys_close(channels[1]);
    }
    if (child > 0) {
        pid_t waited = ipc_sys_wait4(child, &status, 0, NULL);
        result->child_status = status;
        result->shared_futex_wait_wake = waited == child && WIFEXITED(status) &&
            WEXITSTATUS(status) == 0 && result->wake_count == 1 && acknowledged;
        if (waited != child) {
            result->child_errno = errno;
        }
    }
    return false;
}

static const char *json_bool(bool value)
{
    return value ? "true" : "false";
}

static bool required_pass(const probe_result *result)
{
    return result->memfd_seals && result->fork_exec_shared_atomic32 &&
           result->fork_exec_shared_atomic64 && result->atomic32_lock_free &&
           result->atomic64_lock_free && result->shared_futex_wait_wake &&
           result->futex_eagain && result->futex_timeout && result->affinity;
}

static void print_result(bool json, const probe_result *result)
{
    bool pass = required_pass(result);
    if (json) {
        printf("{\"status\":\"%s\",\"required\":{"
               "\"memfd_seals\":%s,\"fork_exec_shared_atomic32\":%s,"
               "\"fork_exec_shared_atomic64\":%s,\"atomic32_lock_free\":%s,"
               "\"atomic64_lock_free\":%s,\"shared_futex_wait_wake\":%s,"
               "\"futex_eagain\":%s,\"futex_timeout\":%s,\"affinity\":%s},"
               "\"optional\":{\"futex_waitv\":%s},\"details\":{"
               "\"setup_status\":%d,\"setup_errno\":%d,\"seals_errno\":%d,"
               "\"child_errno\":%d,\"child_status\":%d,\"wake_count\":%d,"
               "\"eagain_errno\":%d,\"timeout_errno\":%d,\"affinity_errno\":%d,"
               "\"waitv_errno\":%d},\"syscall_count\":%llu}\n",
               pass ? "PASS" : "FAIL", json_bool(result->memfd_seals),
               json_bool(result->fork_exec_shared_atomic32), json_bool(result->fork_exec_shared_atomic64),
               json_bool(result->atomic32_lock_free), json_bool(result->atomic64_lock_free),
               json_bool(result->shared_futex_wait_wake), json_bool(result->futex_eagain),
               json_bool(result->futex_timeout), json_bool(result->affinity),
               json_bool(result->futex_waitv), result->setup_status, result->setup_errno,
               result->seals_errno, result->child_errno, result->child_status, result->wake_count,
               result->eagain_errno, result->timeout_errno, result->affinity_errno,
               result->waitv_errno, (unsigned long long)ipc_sys_count());
    } else {
        printf("%s C capability probe\n", pass ? "PASS" : "FAIL");
        printf("required memfd_seals=%d atomic32=%d atomic64=%d lock_free32=%d lock_free64=%d "
               "shared_futex=%d eagain=%d timeout=%d affinity=%d\n",
               result->memfd_seals, result->fork_exec_shared_atomic32,
               result->fork_exec_shared_atomic64, result->atomic32_lock_free,
               result->atomic64_lock_free, result->shared_futex_wait_wake,
               result->futex_eagain, result->futex_timeout, result->affinity);
        printf("optional futex_waitv=%d errno=%d\n", result->futex_waitv, result->waitv_errno);
    }
}

int ipc_probe(bool json)
{
    const ipc_config config = {.capacity = 2, .max_payload = 64,
                               .notify_mode = IPC_NOTIFY_POLL, .flags = 0, .initial_position = 0};
    ipc_session *session = NULL;
    void *mapping = MAP_FAILED;
    probe_result result = {0};
    int fd = -1;
    int seals;
    probe_page *page;
    struct timespec timeout = {.tv_sec = 0, .tv_nsec = 1000000};
    result.setup_status = ipc_session_create(&config, &session);
    if (result.setup_status != IPC_OK) {
        result.setup_errno = errno;
        goto cleanup;
    }
    fd = ipc_session_memfd(session);
    seals = ipc_sys_fcntl(fd, F_GET_SEALS, 0);
    if (seals < 0) {
        result.seals_errno = errno;
        goto cleanup;
    }
    if ((seals & (F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_SEAL)) !=
        (F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_SEAL)) {
        result.seals_errno = EINVAL;
        goto cleanup;
    }
    errno = 0;
    if (ipc_sys_ftruncate(fd, 0) < 0 && errno == EPERM) {
        errno = 0;
        result.memfd_seals = ipc_sys_ftruncate(fd, (off_t)(IPC_HEADER_SIZE * 2U)) < 0 && errno == EPERM;
    }
    result.seals_errno = errno != 0 ? errno : EIO;
    if (!result.memfd_seals) {
        goto cleanup;
    }
    mapping = ipc_sys_mmap(NULL, IPC_HEADER_SIZE, PROT_READ | PROT_WRITE,
                           MAP_SHARED | MAP_POPULATE, fd, 0);
    if (mapping == MAP_FAILED) {
        result.setup_errno = errno;
        goto cleanup;
    }
    page = (probe_page *)((uint8_t *)mapping + PROBE_OFFSET);
    atomic_init(&page->value32, 0);
    atomic_init(&page->value64, 0);
    atomic_init(&page->futex_word, 0);
    result.atomic32_lock_free = atomic_is_lock_free(&page->value32);
    result.atomic64_lock_free = ATOMIC_LLONG_LOCK_FREE == 2 && atomic_is_lock_free(&page->value64);
    errno = 0;
    result.futex_eagain = ipc_sys_futex_wait(&page->futex_word, 1, &timeout) == -1 && errno == EAGAIN;
    result.eagain_errno = errno;
    errno = 0;
    result.futex_timeout = ipc_sys_futex_wait(&page->futex_word, 0, &timeout) == -1 && errno == ETIMEDOUT;
    result.timeout_errno = errno;
    if (probe_fork_exec(fd, page, &result)) {
        /* 僅 fork 後 exec 失敗的子程序走這裡，避免輸出第二份 parent JSON。 */
        (void)ipc_sys_munmap(mapping, IPC_HEADER_SIZE);
        ipc_session_destroy(session);
        return 1;
    }
    result.affinity = probe_affinity(&result.affinity_errno);
    errno = 0;
    result.futex_waitv = ipc_sys_futex_waitv_probe() == -1 && errno == EAGAIN;
    result.waitv_errno = errno;
cleanup:
    if (mapping != MAP_FAILED) {
        (void)ipc_sys_munmap(mapping, IPC_HEADER_SIZE);
    }
    ipc_session_destroy(session);
    print_result(json, &result);
    return required_pass(&result) ? 0 : 1;
}
