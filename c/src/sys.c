#include "ipc_sys.h"

#include <errno.h>
#include <fcntl.h>
#include <linux/futex.h>
#include <stdatomic.h>
#include <sys/mman.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

static _Atomic uint64_t syscall_count = 0;

static void count_call(void)
{
    (void)atomic_fetch_add_explicit(&syscall_count, UINT64_C(1), memory_order_relaxed);
}

uint64_t ipc_sys_count(void)
{
    return atomic_load_explicit(&syscall_count, memory_order_relaxed);
}

void ipc_sys_reset_count(void)
{
    atomic_store_explicit(&syscall_count, UINT64_C(0), memory_order_relaxed);
}

int ipc_sys_memfd_create(const char *name, unsigned int flags)
{
    count_call();
    return memfd_create(name, flags);
}

int ipc_sys_ftruncate(int fd, off_t size)
{
    count_call();
    return ftruncate(fd, size);
}

int ipc_sys_posix_fallocate(int fd, off_t offset, off_t size)
{
    count_call();
    return posix_fallocate(fd, offset, size);
}

int ipc_sys_fcntl(int fd, int command, long argument)
{
    count_call();
    return fcntl(fd, command, argument);
}

int ipc_sys_fstat(int fd, struct stat *status)
{
    count_call();
    return fstat(fd, status);
}

void *ipc_sys_mmap(void *address, size_t size, int protection, int flags, int fd, off_t offset)
{
    count_call();
    return mmap(address, size, protection, flags, fd, offset);
}

int ipc_sys_munmap(void *address, size_t size)
{
    count_call();
    return munmap(address, size);
}

int ipc_sys_close(int fd)
{
    count_call();
    /* Linux 的 close 遇到 EINTR 也不重試，避免誤關已被重用的 fd。 */
    return close(fd);
}

ssize_t ipc_sys_getrandom(void *buffer, size_t size, unsigned int flags)
{
    count_call();
    return getrandom(buffer, size, flags);
}

pid_t ipc_sys_fork(void)
{
    count_call();
    return fork();
}

int ipc_sys_execv(const char *path, char *const argv[])
{
    count_call();
    return execv(path, argv);
}

int ipc_sys_dup2(int old_fd, int new_fd)
{
    count_call();
    return dup2(old_fd, new_fd);
}

pid_t ipc_sys_wait4(pid_t pid, int *status, int options, struct rusage *usage)
{
    pid_t result;
    do {
        count_call();
        result = wait4(pid, status, options, usage);
    } while (result < 0 && errno == EINTR);
    return result;
}

int ipc_sys_socketpair(int domain, int type, int protocol, int sockets[2])
{
    count_call();
    return socketpair(domain, type, protocol, sockets);
}

ssize_t ipc_sys_send(int fd, const void *buffer, size_t size, int flags)
{
    ssize_t result;
    do {
        count_call();
        result = send(fd, buffer, size, flags);
    } while (result < 0 && errno == EINTR);
    return result;
}

ssize_t ipc_sys_recv(int fd, void *buffer, size_t size, int flags)
{
    ssize_t result;
    do {
        count_call();
        result = recv(fd, buffer, size, flags);
    } while (result < 0 && errno == EINTR);
    return result;
}

int ipc_sys_clock_gettime(clockid_t clock_id, struct timespec *time_value)
{
    return clock_gettime(clock_id, time_value);
}

static int monotonic_milliseconds(uint64_t *out)
{
    struct timespec now;
    if (ipc_sys_clock_gettime(CLOCK_MONOTONIC, &now) != 0) {
        return -1;
    }
    *out = (uint64_t)now.tv_sec * UINT64_C(1000) + (uint64_t)now.tv_nsec / UINT64_C(1000000);
    return 0;
}

int ipc_sys_poll(struct pollfd *fds, nfds_t count, int timeout_ms)
{
    uint64_t deadline = 0;
    int remaining = timeout_ms;
    if (timeout_ms > 0) {
        if (monotonic_milliseconds(&deadline) != 0) {
            return -1;
        }
        deadline += (uint64_t)timeout_ms;
    }
    for (;;) {
        int result;
        count_call();
        result = poll(fds, count, remaining);
        if (result >= 0 || errno != EINTR) {
            return result;
        }
        if (timeout_ms > 0) {
            uint64_t now = 0;
            if (monotonic_milliseconds(&now) != 0) {
                return -1;
            }
            if (now >= deadline) {
                return 0;
            }
            remaining = (int)(deadline - now);
        }
    }
}

int ipc_sys_sched_getaffinity(pid_t pid, size_t size, cpu_set_t *set)
{
    count_call();
    return sched_getaffinity(pid, size, set);
}

int ipc_sys_sched_setaffinity(pid_t pid, size_t size, const cpu_set_t *set)
{
    count_call();
    return sched_setaffinity(pid, size, set);
}

int ipc_sys_sched_yield(void)
{
    count_call();
    return sched_yield();
}

int ipc_sys_kill(pid_t pid, int signal_number)
{
    count_call();
    return kill(pid, signal_number);
}

int ipc_sys_sigaction(int signal_number, const struct sigaction *action, struct sigaction *previous)
{
    count_call();
    return sigaction(signal_number, action, previous);
}

int ipc_sys_clock_nanosleep(clockid_t clock_id, int flags, const struct timespec *request,
                            struct timespec *remaining)
{
    struct timespec current = *request;
    struct timespec rest = {0, 0};
    int result;
    do {
        count_call();
        result = clock_nanosleep(clock_id, flags, &current, &rest);
        if (result == EINTR && (flags & TIMER_ABSTIME) == 0) {
            current = rest;
        }
    } while (result == EINTR);
    if (remaining != NULL && (flags & TIMER_ABSTIME) == 0) {
        *remaining = result == 0 ? (struct timespec){0, 0} : rest;
    }
    return result;
}

int ipc_sys_futex_wait(_Atomic uint32_t *word, uint32_t expected, const struct timespec *timeout)
{
    count_call();
    return (int)syscall(SYS_futex, (uint32_t *)word, FUTEX_WAIT, expected, timeout, NULL, 0);
}

int ipc_sys_futex_wake(_Atomic uint32_t *word, int count)
{
    count_call();
    return (int)syscall(SYS_futex, (uint32_t *)word, FUTEX_WAKE, count, NULL, NULL, 0);
}

int ipc_sys_futex_waitv_probe(void)
{
    count_call();
#ifdef SYS_futex_waitv
    _Atomic uint32_t word = 0;
    struct futex_waitv waiter = {
        .val = 1,
        .uaddr = (uint64_t)(uintptr_t)&word,
        .flags = FUTEX_32,
        .__reserved = 0
    };
    /* 合法的 entry 故意提供不符的值；支援時應回 EAGAIN，不會入睡。 */
    return (int)syscall(SYS_futex_waitv, &waiter, 1U, 0U, NULL, CLOCK_MONOTONIC);
#else
    errno = ENOSYS;
    return -1;
#endif
}
