#ifndef IPC_SYS_H
#define IPC_SYS_H

#include <poll.h>
#include <sched.h>
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <stdatomic.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>

uint64_t ipc_sys_count(void);
void ipc_sys_reset_count(void);
void ipc_sys_set_crash(uint64_t target);
pid_t ipc_sys_getpid(void);
pid_t ipc_sys_getppid(void);
int ipc_sys_prctl_pdeathsig(int signal_number);
int ipc_sys_socket_type(int fd, int *type);
int ipc_sys_mkdir(const char *path, mode_t mode);
int ipc_sys_rename(const char *old_path, const char *new_path);
int ipc_sys_count_fds(void);
_Noreturn void ipc_sys_exit(int status);
int ipc_sys_memfd_create(const char *name, unsigned int flags);
int ipc_sys_ftruncate(int fd, off_t size);
int ipc_sys_posix_fallocate(int fd, off_t offset, off_t size);
int ipc_sys_fcntl(int fd, int command, long argument);
int ipc_sys_fstat(int fd, struct stat *status);
void *ipc_sys_mmap(void *address, size_t size, int protection, int flags, int fd, off_t offset);
int ipc_sys_munmap(void *address, size_t size);
int ipc_sys_close(int fd);
ssize_t ipc_sys_getrandom(void *buffer, size_t size, unsigned int flags);
pid_t ipc_sys_fork(void);
int ipc_sys_execv(const char *path, char *const argv[]);
int ipc_sys_dup2(int old_fd, int new_fd);
pid_t ipc_sys_wait4(pid_t pid, int *status, int options, struct rusage *usage);
int ipc_sys_socketpair(int domain, int type, int protocol, int sockets[2]);
ssize_t ipc_sys_send(int fd, const void *buffer, size_t size, int flags);
ssize_t ipc_sys_recv(int fd, void *buffer, size_t size, int flags);
int ipc_sys_poll(struct pollfd *fds, nfds_t count, int timeout_ms);
int ipc_sys_sched_getaffinity(pid_t pid, size_t size, cpu_set_t *set);
int ipc_sys_sched_setaffinity(pid_t pid, size_t size, const cpu_set_t *set);
int ipc_sys_sched_yield(void);
int ipc_sys_kill(pid_t pid, int signal_number);
int ipc_sys_sigaction(int signal_number, const struct sigaction *action, struct sigaction *previous);
int ipc_sys_clock_gettime(clockid_t clock, struct timespec *time_value);
int ipc_sys_clock_nanosleep(clockid_t clock, int flags, const struct timespec *request,
                            struct timespec *remaining);
int ipc_sys_futex_wait(_Atomic uint32_t *word, uint32_t expected, const struct timespec *timeout);
int ipc_sys_futex_wake(_Atomic uint32_t *word, int count);
int ipc_sys_futex_waitv_probe(void);

#endif
