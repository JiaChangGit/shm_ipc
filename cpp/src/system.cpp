#include "system.hpp"

#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <linux/futex.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

namespace ipc::sys {
namespace {
std::atomic<std::uint64_t> calls{0};
std::atomic<std::uint64_t> crash_at{0};

void enter() noexcept
{
    const auto n=calls.fetch_add(1,std::memory_order_relaxed)+1;
    const auto target=crash_at.load(std::memory_order_relaxed);
    if (target!=0 && n==target) {
        // 注入本身留在 L0，不能再經包裝造成計數遞迴。
        (void)::kill(::getpid(),SIGKILL);
        ::_exit(128+SIGKILL);
    }
}

bool monotonic_ns(std::uint64_t& out) noexcept
{
    timespec value{};
    if (::clock_gettime(CLOCK_MONOTONIC,&value)!=0) return false;
    out=static_cast<std::uint64_t>(value.tv_sec)*1000000000ULL
        +static_cast<std::uint64_t>(value.tv_nsec);
    return true;
}
} // namespace

std::uint64_t count() noexcept { return calls.load(std::memory_order_relaxed); }
void reset_count() noexcept { calls.store(0,std::memory_order_relaxed); }
void set_crash(std::uint64_t target) noexcept { crash_at.store(target,std::memory_order_relaxed); }
int memfd_create(const char* name,unsigned flags) noexcept { enter(); return ::memfd_create(name,flags); }
int ftruncate(int fd,off_t size) noexcept { enter(); return ::ftruncate(fd,size); }
int posix_fallocate(int fd,off_t offset,off_t length) noexcept { enter(); return ::posix_fallocate(fd,offset,length); }
int fcntl(int fd,int operation,long argument) noexcept { enter(); return ::fcntl(fd,operation,argument); }
int fstat(int fd,struct stat* value) noexcept { enter(); return ::fstat(fd,value); }
void* mmap(void* address,std::size_t size,int protection,int flags,int fd,off_t offset) noexcept
{ enter(); return ::mmap(address,size,protection,flags,fd,offset); }
int munmap(void* address,std::size_t size) noexcept { enter(); return ::munmap(address,size); }
int close(int fd) noexcept
{
    enter();
    // Linux 的 close 即使回 EINTR 也不能重試，以免關掉被重用的 fd。
    return ::close(fd);
}
ssize_t getrandom(void* buffer,std::size_t size,unsigned flags) noexcept
{ enter(); return ::getrandom(buffer,size,flags); }
pid_t fork() noexcept { enter(); return ::fork(); }
int execv(const char* path,char* const argv[]) noexcept { enter(); return ::execv(path,argv); }
int dup2(int old_fd,int new_fd) noexcept { enter(); return ::dup2(old_fd,new_fd); }
pid_t wait4(pid_t pid,int* status,int options,struct rusage* usage) noexcept
{
    for (;;) {
        enter();
        const auto result=::wait4(pid,status,options,usage);
        if (result>=0 || errno!=EINTR) return result;
    }
}
int socketpair(int domain,int type,int protocol,int sockets[2]) noexcept
{ enter(); return ::socketpair(domain,type,protocol,sockets); }
ssize_t send(int fd,const void* buffer,std::size_t size,int flags) noexcept
{
    for (;;) {
        enter();
        const auto result=::send(fd,buffer,size,flags);
        if (result>=0 || errno!=EINTR) return result;
    }
}
ssize_t recv(int fd,void* buffer,std::size_t size,int flags) noexcept
{
    for (;;) {
        enter();
        const auto result=::recv(fd,buffer,size,flags);
        if (result>=0 || errno!=EINTR) return result;
    }
}
int poll(struct pollfd* descriptors,nfds_t size,int timeout_ms) noexcept
{
    enter();
    std::uint64_t deadline=0;
    if (timeout_ms>0) {
        if (!monotonic_ns(deadline)) return -1;
        deadline+=static_cast<std::uint64_t>(timeout_ms)*1000000ULL;
    }
    int remaining=timeout_ms;
    for (;;) {
        const int result=::poll(descriptors,size,remaining);
        if (result>=0 || errno!=EINTR) return result;
        if (timeout_ms>0) {
            std::uint64_t now=0;
            if (!monotonic_ns(now)) return -1;
            if (now>=deadline) return 0;
            remaining=static_cast<int>((deadline-now+999999ULL)/1000000ULL);
        }
        enter();
    }
}
int sched_getaffinity(pid_t pid,std::size_t size,cpu_set_t* cpus) noexcept
{ enter(); return ::sched_getaffinity(pid,size,cpus); }
int sched_setaffinity(pid_t pid,std::size_t size,const cpu_set_t* cpus) noexcept
{ enter(); return ::sched_setaffinity(pid,size,cpus); }
int sched_yield() noexcept { enter(); return ::sched_yield(); }
int kill(pid_t pid,int number) noexcept { enter(); return ::kill(pid,number); }
int sigaction(int number,const struct sigaction* action,struct sigaction* previous) noexcept
{ enter(); return ::sigaction(number,action,previous); }
pid_t getpid() noexcept { enter(); return ::getpid(); }
pid_t getppid() noexcept { enter(); return ::getppid(); }
int prctl_pdeathsig(int number) noexcept { enter(); return ::prctl(PR_SET_PDEATHSIG,number,0L,0L,0L); }
int socket_type(int fd,int* type) noexcept
{
    enter();
    socklen_t size=sizeof(*type);
    return ::getsockopt(fd,SOL_SOCKET,SO_TYPE,type,&size);
}
int mkdir(const char* name,mode_t mode) noexcept { enter(); return ::mkdir(name,mode); }
int rename(const char* before,const char* after) noexcept { enter(); return ::rename(before,after); }
int count_fds() noexcept
{
    enter();
    auto* directory=::opendir("/proc/self/fd");
    if (directory==nullptr) return -1;
    int entries=0;
    errno=0;
    while (auto* item=::readdir(directory)) {
        if (std::strcmp(item->d_name,".")!=0 && std::strcmp(item->d_name,"..")!=0) ++entries;
    }
    int error=errno;
    if (::closedir(directory)!=0 && error==0) error=errno;
    errno=error;
    return error==0 ? entries : -1;
}
[[noreturn]] void exit(int status) noexcept { enter(); ::_exit(status); }
int clock_gettime(clockid_t clock,timespec* value) noexcept { return ::clock_gettime(clock,value); }
int clock_nanosleep(clockid_t clock,int flags,const timespec* request,timespec* remaining) noexcept
{
    timespec next=*request;
    timespec rest{};
    for (;;) {
        enter();
        const int result=::clock_nanosleep(clock,flags,&next,&rest);
        if (result!=EINTR) {
            if (remaining!=nullptr && (flags&TIMER_ABSTIME)==0)
                *remaining=result==0 ? timespec{} : rest;
            return result;
        }
        if ((flags&TIMER_ABSTIME)==0) next=rest;
    }
}
int futex_wait(std::uint32_t* word,std::uint32_t expected,const timespec* timeout) noexcept
{ enter(); return static_cast<int>(::syscall(SYS_futex,word,FUTEX_WAIT,expected,timeout,nullptr,0)); }
int futex_wake(std::uint32_t* word,int number) noexcept
{ enter(); return static_cast<int>(::syscall(SYS_futex,word,FUTEX_WAKE,number,nullptr,nullptr,0)); }
int futex_waitv_probe() noexcept
{
    enter();
#ifdef SYS_futex_waitv
    std::uint32_t value=0;
    futex_waitv entry{};
    entry.val=1;
    entry.uaddr=reinterpret_cast<std::uintptr_t>(&value);
    entry.flags=FUTEX_32;
    return static_cast<int>(::syscall(SYS_futex_waitv,&entry,1U,0U,nullptr,CLOCK_MONOTONIC));
#else
    errno=ENOSYS;
    return -1;
#endif
}
} // namespace ipc::sys
