#pragma once

#include <cstddef>
#include <cstdint>
#include <poll.h>
#include <sched.h>
#include <signal.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>

namespace ipc::sys {
[[nodiscard]] std::uint64_t count() noexcept;
void reset_count() noexcept;
void set_crash(std::uint64_t target) noexcept;
[[nodiscard]] int memfd_create(const char*,unsigned int) noexcept;
[[nodiscard]] int ftruncate(int,off_t) noexcept;
[[nodiscard]] int posix_fallocate(int,off_t,off_t) noexcept;
[[nodiscard]] int fcntl(int,int,long argument=0) noexcept;
[[nodiscard]] int fstat(int,struct stat*) noexcept;
[[nodiscard]] void* mmap(void*,std::size_t,int,int,int,off_t) noexcept;
[[nodiscard]] int munmap(void*,std::size_t) noexcept;
[[nodiscard]] int close(int) noexcept;
[[nodiscard]] ssize_t getrandom(void*,std::size_t,unsigned int) noexcept;
[[nodiscard]] pid_t fork() noexcept;
[[nodiscard]] int execv(const char*,char* const[]) noexcept;
[[nodiscard]] int dup2(int,int) noexcept;
[[nodiscard]] pid_t wait4(pid_t,int*,int,struct rusage*) noexcept;
[[nodiscard]] int socketpair(int,int,int,int[2]) noexcept;
[[nodiscard]] ssize_t send(int,const void*,std::size_t,int) noexcept;
[[nodiscard]] ssize_t recv(int,void*,std::size_t,int) noexcept;
[[nodiscard]] int poll(struct pollfd*,nfds_t,int) noexcept;
[[nodiscard]] int sched_getaffinity(pid_t,std::size_t,cpu_set_t*) noexcept;
[[nodiscard]] int sched_setaffinity(pid_t,std::size_t,const cpu_set_t*) noexcept;
[[nodiscard]] int sched_yield() noexcept;
[[nodiscard]] int kill(pid_t,int) noexcept;
[[nodiscard]] int sigaction(int,const struct sigaction*,struct sigaction*) noexcept;
[[nodiscard]] pid_t getpid() noexcept;
[[nodiscard]] pid_t getppid() noexcept;
[[nodiscard]] int prctl_pdeathsig(int) noexcept;
[[nodiscard]] int socket_type(int,int*) noexcept;
[[nodiscard]] int mkdir(const char*,mode_t) noexcept;
[[nodiscard]] int rename(const char*,const char*) noexcept;
[[nodiscard]] int count_fds() noexcept;
[[noreturn]] void exit(int) noexcept;
[[nodiscard]] int clock_gettime(clockid_t,struct timespec*) noexcept;
[[nodiscard]] int clock_nanosleep(clockid_t,int,const struct timespec*,struct timespec*) noexcept;
[[nodiscard]] int futex_wait(std::uint32_t*,std::uint32_t,const struct timespec*) noexcept;
[[nodiscard]] int futex_wake(std::uint32_t*,int) noexcept;
[[nodiscard]] int futex_waitv_probe() noexcept;
} // namespace ipc::sys
