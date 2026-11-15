#include "ipc.hpp"
#include "probe.hpp"
#include "system.hpp"

#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <fcntl.h>
#include <iostream>
#include <limits>
#include <memory>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/wait.h>

namespace ipc {
namespace {
constexpr std::size_t page_size=4096;
constexpr std::uint64_t five_seconds=5000000000ULL;
constexpr std::uint32_t child_value32=0x12345678U;
constexpr std::uint64_t child_value64=0x100000007ULL;

struct alignas(64) ProbePage {
    std::uint32_t value32=0;
    std::uint32_t wait_word=0;
    std::uint64_t value64=0;
};
static_assert(offsetof(ProbePage,value32)==0);
static_assert(offsetof(ProbePage,wait_word)==4);
static_assert(offsetof(ProbePage,value64)==8);
static_assert(alignof(ProbePage)>=std::atomic_ref<std::uint64_t>::required_alignment);
static_assert(offsetof(ProbePage,wait_word)%std::atomic_ref<std::uint32_t>::required_alignment==0);

bool now_ns(std::uint64_t& out) noexcept
{
    timespec time{};
    if(sys::clock_gettime(CLOCK_MONOTONIC,&time)!=0) return false;
    out=static_cast<std::uint64_t>(time.tv_sec)*1000000000ULL
        +static_cast<std::uint64_t>(time.tv_nsec);
    return true;
}

bool deadline(std::uint64_t& out) noexcept
{
    if(!now_ns(out) || out>std::numeric_limits<std::uint64_t>::max()-five_seconds) return false;
    out+=five_seconds;
    return true;
}

// 探測通道使用自己的固定封包，不依賴尚未建立的 runtime 控制層。
bool send_packet(int fd,char type,int error) noexcept
{
    std::uint8_t bytes[8]{};
    bytes[0]=static_cast<std::uint8_t>(type);
    const auto code=static_cast<std::uint32_t>(error);
    for(unsigned i=0;i<4;++i) bytes[i+4]=static_cast<std::uint8_t>(code>>(i*8U));
    return sys::send(fd,bytes,sizeof(bytes),MSG_NOSIGNAL)==static_cast<ssize_t>(sizeof(bytes));
}

bool receive_packet(int fd,char& type,int& error) noexcept
{
    pollfd item{fd,static_cast<short>(POLLIN|POLLRDHUP),0};
    if(sys::poll(&item,1,5000)<=0 || (item.revents&POLLIN)==0) return false;
    std::uint8_t bytes[9]{};
    if(sys::recv(fd,bytes,sizeof(bytes),MSG_DONTWAIT|MSG_TRUNC)!=8) return false;
    std::uint32_t code=0;
    for(unsigned i=0;i<4;++i) code|=static_cast<std::uint32_t>(bytes[i+4])<<(i*8U);
    if(code>static_cast<std::uint32_t>(std::numeric_limits<int>::max())) return false;
    type=static_cast<char>(bytes[0]);
    error=static_cast<int>(code);
    return true;
}

struct Child {
    pid_t pid=-1;
    int status=0;
    bool reaped=false;

    bool finish() noexcept
    {
        std::uint64_t limit=0;
        if(pid<=0 || !deadline(limit)) return false;
        for(;;) {
            const auto result=sys::wait4(pid,&status,WNOHANG,nullptr);
            if(result==pid) { reaped=true; return true; }
            if(result<0) return false;
            std::uint64_t current=0;
            if(!now_ns(current) || current>=limit) return false;
            (void)sys::sched_yield();
        }
    }
    void cleanup() noexcept
    {
        if(pid>0 && !reaped) {
            (void)sys::kill(pid,SIGKILL);
            reaped=sys::wait4(pid,&status,0,nullptr)==pid;
        }
    }
    ~Child() { cleanup(); }
};

struct Result {
    bool seals=false,atomic32=false,atomic64=false,wake=false,eagain=false,timeout=false,affinity=false;
    bool waitv=false;
    int setup_status=0,setup_errno=0,seals_errno=0,child_errno=-1,child_status=-1;
    int wake_count=0,eagain_errno=0,timeout_errno=0,affinity_errno=0,waitv_errno=0;
};

bool probe_process(Result& result)
{
    UniqueFd memory;
    UniqueFd parent_socket;
    UniqueFd child_socket;
    UniqueFd socket_copy;
    UniqueFd memory_copy;
    Mapping mapping;
    Child child;
    const auto setup=[&]() -> bool {
        const auto failed=[&]() -> bool {
            result.setup_status=static_cast<int>(Status::system_error);
            result.setup_errno=errno;
            return false;
        };
        memory.reset(sys::memfd_create("ipc_cpp_probe",MFD_CLOEXEC|MFD_ALLOW_SEALING));
        if(memory.get()<0) return failed();
        if(sys::ftruncate(memory.get(),static_cast<off_t>(page_size))!=0) return failed();
        const int allocation=sys::posix_fallocate(memory.get(),0,static_cast<off_t>(page_size));
        if(allocation!=0) {errno=allocation;return failed();}
        constexpr int seals=F_SEAL_SHRINK|F_SEAL_GROW|F_SEAL_SEAL;
        if(sys::fcntl(memory.get(),F_ADD_SEALS,seals)<0) return failed();
        const int observed=sys::fcntl(memory.get(),F_GET_SEALS);
        errno=0;
        const int grow=sys::ftruncate(memory.get(),static_cast<off_t>(page_size+1));
        const int grow_errno=errno;
        errno=0;
        const int shrink=sys::ftruncate(memory.get(),static_cast<off_t>(page_size-1));
        result.seals_errno=errno;
        result.seals=observed>=0 && (observed&seals)==seals && grow<0 && grow_errno==EPERM
            && shrink<0 && result.seals_errno==EPERM;
        if(!result.seals) return false;
        void* address=sys::mmap(nullptr,page_size,PROT_READ|PROT_WRITE,
                                MAP_SHARED|MAP_POPULATE,memory.get(),0);
        if(address==MAP_FAILED) return failed();
        mapping=Mapping(address,page_size,true);
        auto* page=std::construct_at(static_cast<ProbePage*>(mapping.data()));
        int sockets[2]{-1,-1};
        if(sys::socketpair(AF_UNIX,SOCK_SEQPACKET|SOCK_CLOEXEC,0,sockets)!=0) return failed();
        parent_socket.reset(sockets[0]);
        child_socket.reset(sockets[1]);
        socket_copy.reset(sys::fcntl(child_socket.get(),F_DUPFD_CLOEXEC,10));
        if(socket_copy.get()<0) return failed();
        memory_copy.reset(sys::fcntl(memory.get(),F_DUPFD_CLOEXEC,10));
        if(memory_copy.get()<0) return failed();
        child.pid=sys::fork();
        if(child.pid<0) return failed();
        if(child.pid==0) {
            // 來源先搬到 >=10，避免原 fd 3/4 在 dup2 時互相覆蓋。
            sys::set_crash(0);
            if(sys::dup2(socket_copy.get(),3)<0 || sys::dup2(memory_copy.get(),4)<0) sys::exit(4);
            char executable[]="/proc/self/exe";
            char command[]="probe-child";
            char* arguments[]{executable,command,nullptr};
            (void)sys::execv(executable,arguments);
            sys::exit(4);
        }
        child_socket.reset();
        socket_copy.reset();
        memory_copy.reset();
        char packet=0;
        if(!receive_packet(parent_socket.get(),packet,result.child_errno) || packet!='R') return false;
        // ready 只證明前置設定成功；接下來若中斷，不能把 0 當成 child 的最終 errno。
        result.child_errno=-1;
        result.atomic32=std::atomic_ref(page->value32).load(std::memory_order_acquire)==child_value32;
        result.atomic64=std::atomic_ref(page->value64).load(std::memory_order_acquire)==child_value64;
        std::uint64_t limit=0;
        if(!deadline(limit)) return failed();
        for(;;) {
            const int woke=sys::futex_wake(&page->wait_word,1);
            if(woke<0) return failed();
            if(woke==1) {result.wake_count=woke;break;}
            // wake=0 合法，表示 child 還在 ready 封包與 kernel 登記之間。
            // 不改 predicate，直到取得 wake=1 才能聲稱實際叫醒等待者。
            std::uint64_t current=0;
            if(!now_ns(current) || current>=limit) return false;
            pollfd connection{parent_socket.get(),static_cast<short>(POLLIN|POLLRDHUP),0};
            if(sys::poll(&connection,1,0)<0 || (connection.revents&(POLLIN|POLLHUP|POLLRDHUP|POLLERR))) return false;
            (void)sys::sched_yield();
        }
        if(!receive_packet(parent_socket.get(),packet,result.child_errno) || packet!='D') return false;
        if(!child.finish()) return false;
        result.child_status=WIFEXITED(child.status)?WEXITSTATUS(child.status):128+WTERMSIG(child.status);
        result.wake=result.wake_count==1 && result.child_status==0 && result.child_errno==0;
        return result.atomic32 && result.atomic64 && result.wake;
    };
    const bool okay=setup();
    child.cleanup();
    if(child.reaped)
        result.child_status=WIFEXITED(child.status)?WEXITSTATUS(child.status):128+WTERMSIG(child.status);
    return okay;
}
} // namespace

int probe_child()
{
    UniqueFd control(3),memory(4);
    int socket_kind=0;
    if(sys::socket_type(control.get(),&socket_kind)!=0 || socket_kind!=SOCK_SEQPACKET) {
        std::cerr<<"ERROR: invalid probe control socket\n";
        return 4;
    }
    const auto failure=[&](int error) {
        (void)send_packet(control.get(),'F',error);
        return 4;
    };
    struct stat info{};
    if(sys::fstat(memory.get(),&info)!=0) return failure(errno);
    const int seals=sys::fcntl(memory.get(),F_GET_SEALS);
    constexpr int expected=F_SEAL_SHRINK|F_SEAL_GROW|F_SEAL_SEAL;
    if(info.st_size!=static_cast<off_t>(page_size) || seals<0 || (seals&expected)!=expected
       || (seals&F_SEAL_WRITE)!=0) return failure(EINVAL);
    void* address=sys::mmap(nullptr,page_size,PROT_READ|PROT_WRITE,
                            MAP_SHARED|MAP_POPULATE,memory.get(),0);
    if(address==MAP_FAILED) return failure(errno);
    Mapping mapping(address,page_size,true);
    memory.reset();
    auto* page=static_cast<ProbePage*>(mapping.data());
    std::atomic_ref(page->value32).store(child_value32,std::memory_order_release);
    std::atomic_ref(page->value64).store(child_value64,std::memory_order_release);
    if(!send_packet(control.get(),'R',0)) return 4;
    const timespec timeout{5,0};
    const int waited=sys::futex_wait(&page->wait_word,0,&timeout);
    if(waited!=0) return failure(errno);
    return send_packet(control.get(),'D',0)?0:4;
}

int probe(bool json)
{
    Result result;
    const bool process_ok=probe_process(result);
    alignas(64) std::uint32_t word=0;
    const timespec duration{0,1000000};
    errno=0;
    const int mismatch=sys::futex_wait(&word,1,&duration);
    result.eagain_errno=errno;
    result.eagain=mismatch<0 && result.eagain_errno==EAGAIN;
    errno=0;
    const int expired=sys::futex_wait(&word,0,&duration);
    result.timeout_errno=errno;
    result.timeout=expired<0 && result.timeout_errno==ETIMEDOUT;
    cpu_set_t cpus;
    CPU_ZERO(&cpus);
    errno=0;
    result.affinity=sys::sched_getaffinity(0,sizeof(cpus),&cpus)==0
        && sys::sched_setaffinity(0,sizeof(cpus),&cpus)==0;
    result.affinity_errno=errno;
    errno=0;
    const int waitv=sys::futex_waitv_probe();
    result.waitv_errno=errno;
    result.waitv=waitv<0 && result.waitv_errno==EAGAIN;
    constexpr bool atomic32=std::atomic_ref<std::uint32_t>::is_always_lock_free;
    constexpr bool atomic64=std::atomic_ref<std::uint64_t>::is_always_lock_free;
    const bool okay=process_ok && result.seals && atomic32 && atomic64
        && result.eagain && result.timeout && result.affinity;
    if(json) {
        std::cout<<std::boolalpha<<"{\"status\":\""<<(okay?"PASS":"FAIL")
            <<"\",\"required\":{\"memfd_seals\":"<<result.seals
            <<",\"fork_exec_shared_atomic32\":"<<result.atomic32
            <<",\"fork_exec_shared_atomic64\":"<<result.atomic64
            <<",\"atomic32_lock_free\":"<<atomic32<<",\"atomic64_lock_free\":"<<atomic64
            <<",\"shared_futex_wait_wake\":"<<result.wake
            <<",\"futex_eagain\":"<<result.eagain<<",\"futex_timeout\":"<<result.timeout
            <<",\"affinity\":"<<result.affinity<<"},\"optional\":{\"futex_waitv\":"<<result.waitv
            <<"},\"details\":{\"setup_status\":"<<result.setup_status<<",\"setup_errno\":"<<result.setup_errno
            <<",\"seals_errno\":"<<result.seals_errno<<",\"child_errno\":"<<result.child_errno
            <<",\"child_status\":"<<result.child_status<<",\"wake_count\":"<<result.wake_count
            <<",\"eagain_errno\":"<<result.eagain_errno<<",\"timeout_errno\":"<<result.timeout_errno
            <<",\"affinity_errno\":"<<result.affinity_errno<<",\"waitv_errno\":"<<result.waitv_errno
            <<"},\"syscall_count\":"<<sys::count()<<"}\n";
    } else {
        std::cout<<(okay?"PASS":"FAIL")<<" C++ capabilities; futex_waitv="
                 <<(result.waitv?"supported":"unavailable")<<'\n';
    }
    return okay?0:2;
}
} // namespace ipc
