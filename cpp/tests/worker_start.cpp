#include "runtime.hpp"
#include "system.hpp"
#include <array>
#include <cerrno>
#include <fcntl.h>
#include <iostream>
#include <signal.h>
#include <sys/socket.h>
#include <sys/wait.h>

namespace {
#define CHECK(expression) do { if(!(expression)) { \
    std::cerr<<"FAIL worker_start case="<<name<<" line="<<__LINE__<<" "<<#expression<<" errno="<<errno<<"\n";return false; } } while(false)
struct Child {
    pid_t pid=0;
    bool reaped=false;
    ~Child() {
        if(pid>0 && !reaped) {
            (void)ipc::sys::kill(pid,SIGKILL);
            int status=0;(void)ipc::sys::wait4(pid,&status,0,nullptr);
        }
    }
    bool exit_is(int expected,std::uint64_t deadline) {
        while(ipc::runtime::now_ns()<deadline) {
            int status=0;
            const auto result=ipc::sys::wait4(pid,&status,WNOHANG,nullptr);
            if(result==pid) {reaped=true;return WIFEXITED(status) && WEXITSTATUS(status)==expected;}
            if(result<0) return false;
            (void)ipc::sys::sched_yield();
        }
        return false;
    }
};
int frame_before(int fd,ipc::runtime::Frame& frame,std::uint64_t deadline) {
    const auto now=ipc::runtime::now_ns();
    if(now==0 || now>=deadline) return -1;
    pollfd event{fd,POLLIN|POLLRDHUP,0};
    const auto ms=(deadline-now+999999ULL)/1000000ULL;
    if(ipc::sys::poll(&event,1,static_cast<int>(ms))<=0) return -1;
    return ipc::runtime::recv_frame(fd,frame,MSG_DONTWAIT);
}
bool run(const char* name,const char* directory,ipc::runtime::ProcessRole role,ipc::State state,
         std::uint32_t type,std::uint32_t code,std::uint64_t arg,int expected_exit) {
    ipc::Session session;
    const ipc::Config config{2,64,ipc::Notify::always,0,0};
    CHECK(ipc::Session::create(config,session)==ipc::Status::ok);
    ipc::runtime::Options options;
    options.config=config;options.out_dir=directory;options.role=role;
    options.generation=session.generation();options.parent_pid=ipc::sys::getpid();
    options.messages=1;options.op_timeout_ns=1000000000ULL;
    int sockets[2]{-1,-1};
    CHECK(ipc::sys::socketpair(AF_UNIX,SOCK_SEQPACKET|SOCK_CLOEXEC,0,sockets)==0);
    ipc::UniqueFd parent{sockets[0]},child_end{sockets[1]};
    ipc::UniqueFd socket_duplicate{ipc::sys::fcntl(child_end.get(),F_DUPFD_CLOEXEC,10)};
    ipc::UniqueFd memory_duplicate{ipc::sys::fcntl(session.memfd(),F_DUPFD_CLOEXEC,10)};
    CHECK(socket_duplicate.get()>=10 && memory_duplicate.get()>=10);
    const auto pid=ipc::sys::fork();CHECK(pid>=0);
    if(pid==0) {
        ipc::sys::set_crash(0);ipc::sys::reset_count();
        parent.reset();child_end.reset();session=ipc::Session{};
        if(ipc::sys::dup2(socket_duplicate.get(),3)<0 || ipc::sys::dup2(memory_duplicate.get(),4)<0)
            ipc::sys::exit(99);
        socket_duplicate.reset();memory_duplicate.reset();
        // 不 exec，刻意在 ATTACHED 與 START 間固定狀態；真正 exec 由 run Gate 驗證。
        const int result=ipc::runtime::worker(options);
        ipc::sys::exit(result);
    }
    Child child{pid,false};
    child_end.reset();socket_duplicate.reset();memory_duplicate.reset();
    ipc::runtime::Frame frame{};
    CHECK(frame_before(parent.get(),frame,ipc::runtime::now_ns()+2000000000ULL)==1);
    CHECK(frame.type==ipc::runtime::attached && frame.code==0 && frame.arg==0);
    CHECK(session.set_state(state)==ipc::Status::ok);
    CHECK(ipc::runtime::send_frame(parent.get(),type,code,arg));
    CHECK(frame_before(parent.get(),frame,ipc::runtime::now_ns()+2000000000ULL)==1);
    if(expected_exit==0) {
        const auto done=role==ipc::runtime::ProcessRole::producer ? ipc::runtime::producer_done : ipc::runtime::consumer_done;
        CHECK(frame.type==done && frame.code==0 && frame.arg==0);
    } else CHECK(frame.type==ipc::runtime::fatal && frame.code>0 && frame.code<=11);
    const auto reported_code=frame.code;
    CHECK(frame_before(parent.get(),frame,ipc::runtime::now_ns()+2000000000ULL)==0);
    CHECK(child.exit_is(expected_exit,ipc::runtime::now_ns()+2000000000ULL));
    std::cout<<"PASS worker_start case="<<name<<" exit="<<expected_exit<<" code="<<reported_code<<"\n";
    return true;
}
} // namespace
int main(int argc,char** argv) {
    if(argc!=2) {std::cerr<<"ERROR: worker_start requires an existing output directory\n";return 1;}
    using ipc::runtime::ProcessRole;
    struct Case {const char* name;ProcessRole role;ipc::State state;std::uint32_t type,code;std::uint64_t arg;int exit;};
    const std::array cases{
        Case{"consumer_draining",ProcessRole::consumer,ipc::State::draining,ipc::runtime::start,0,0,0},
        Case{"producer_stopping",ProcessRole::producer,ipc::State::stopping,ipc::runtime::start,0,0,0},
        Case{"bad_type",ProcessRole::consumer,ipc::State::running,99,0,0,4},
        Case{"bad_code",ProcessRole::consumer,ipc::State::running,ipc::runtime::start,1,0,4},
        Case{"bad_arg",ProcessRole::consumer,ipc::State::running,ipc::runtime::start,0,1,4},
        Case{"still_ready",ProcessRole::consumer,ipc::State::ready,ipc::runtime::start,0,0,4},
        Case{"producer_draining",ProcessRole::producer,ipc::State::draining,ipc::runtime::start,0,0,4}};
    for(const auto& test:cases)
        if(!run(test.name,argv[1],test.role,test.state,test.type,test.code,test.arg,test.exit)) return 1;
    return 0;
}
