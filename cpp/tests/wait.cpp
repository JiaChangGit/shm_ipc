#include "ipc.hpp"
#include "internal.hpp"
#include "selftest.hpp"
#include "system.hpp"

#include <array>
#include <atomic>
#include <cerrno>
#include <cstring>
#include <iostream>
#include <memory>
#include <pthread.h>
#include <signal.h>
#include <string_view>
#include <sys/socket.h>
#include <sys/wait.h>
#include <thread>
#include <utility>

namespace {
using ipc::Status;
using ipc::detail::atomic;
using Header=ipc::detail::Header;
#define CHECK(expression) do { if(!(expression)) { \
    std::cerr<<"FAIL "<<__func__<<":"<<__LINE__<<" "<<#expression<<"\n";return false; } } while(false)

std::uint64_t now_ns() {
    timespec t{};
    if(ipc::sys::clock_gettime(CLOCK_MONOTONIC,&t)!=0) return 0;
    return static_cast<std::uint64_t>(t.tv_sec)*1000000000ULL+static_cast<std::uint64_t>(t.tv_nsec);
}
bool sleep_ns(std::uint64_t duration) {
    const timespec t{static_cast<time_t>(duration/1000000000ULL),static_cast<long>(duration%1000000000ULL)};
    return ipc::sys::clock_nanosleep(CLOCK_MONOTONIC,0,&t,nullptr)==0;
}
struct Pair {
    ipc::Session session;
    ipc::Producer producer;
    ipc::Consumer consumer;
    bool start(ipc::Notify mode=ipc::Notify::cond,std::uint32_t capacity=2,
               const ipc::WaitOptions& p={},const ipc::WaitOptions& c={}) {
        return ipc::Session::create({capacity,64,mode,0,0},session)==Status::ok
            && ipc::Producer::open_fd(session.memfd(),session.generation(),p,producer)==Status::ok
            && ipc::Consumer::open_fd(session.memfd(),session.generation(),c,consumer)==Status::ok
            && session.set_state(ipc::State::running)==Status::ok;
    }
    Header& header() {return *static_cast<Header*>(session.data());}
};
bool packet(int fd,void* bytes,std::size_t size,std::uint64_t deadline) {
    const auto now=now_ns();
    if(now==0 || now>=deadline) return false;
    const auto ms=(deadline-now+999999ULL)/1000000ULL;
    pollfd event{fd,POLLIN|POLLRDHUP,0};
    if(ipc::sys::poll(&event,1,static_cast<int>(ms))<=0) return false;
    return ipc::sys::recv(fd,bytes,size,MSG_DONTWAIT|MSG_TRUNC)==static_cast<ssize_t>(size);
}
struct Child {
    pid_t pid=0;
    bool reaped=false;
    ~Child() {
        if(pid>0 && !reaped) {
            (void)ipc::sys::kill(pid,SIGKILL);
            int status=0;
            (void)ipc::sys::wait4(pid,&status,0,nullptr);
        }
    }
    bool clean_exit(std::uint64_t deadline) {
        while(now_ns()<deadline) {
            int status=0;
            const auto result=ipc::sys::wait4(pid,&status,WNOHANG,nullptr);
            if(result==pid) {reaped=true;return WIFEXITED(status) && WEXITSTATUS(status)==0;}
            if(result<0) return false;
            (void)ipc::sys::sched_yield();
        }
        return false;
    }
};

bool U11() {
    for(const auto mode:{ipc::Notify::poll,ipc::Notify::always,ipc::Notify::cond}) {
        Pair pair;CHECK(pair.start(mode));
        std::array<std::uint8_t,64> bytes{};std::uint32_t length=99;
        const auto start=now_ns();CHECK(start!=0);
        CHECK(pair.consumer.recv_until(bytes,length,start+200000000ULL)==Status::timeout);
        const auto elapsed=now_ns()-start;
        CHECK(elapsed>=200000000ULL && elapsed<=400000000ULL && length==99);
        const auto stats=pair.consumer.wait_stats();
        CHECK(stats.op_timeouts==1);
        CHECK(atomic(pair.header().not_empty_waiters).load()==0);
        if(mode==ipc::Notify::poll) CHECK(stats.futex_waits==0 && stats.futex_wakes==0);
        else CHECK(stats.futex_waits>0);
        std::cout<<"PASS U11 mode="<<static_cast<unsigned>(mode)<<" elapsed_ms="<<elapsed/1000000ULL<<"\n";
    }
    return true;
}

bool U12() {
    for(const auto mode:{ipc::Notify::poll,ipc::Notify::always,ipc::Notify::cond}) {
        {
            Pair pair;CHECK(pair.start(mode));
            for(const auto value:std::array<std::uint8_t,2>{11,22}) {
                ipc::SendLease lease;CHECK(pair.producer.claim(lease)==Status::ok);
                lease.bytes()[0]=value;CHECK(lease.stage(1)==Status::ok);
            }
            CHECK(pair.session.tail()==0 && pair.producer.staged_count()==2);
            Status waiting=Status::system_error;
            const auto deadline=now_ns()+300000000ULL;
            std::thread producer([&]{waiting=pair.producer.wait_writable(deadline);});
            bool correct=true;
            for(const auto expected:std::array<std::uint8_t,2>{11,22}) {
                std::array<std::uint8_t,1> out{};std::uint32_t length=0;
                const auto result=pair.consumer.recv_until(out,length,deadline);
                if(result!=Status::ok || length!=1 || out[0]!=expected) {correct=false;break;}
            }
            producer.join();
            CHECK(correct && waiting==Status::ok);
            CHECK(pair.producer.staged_count()==0 && pair.session.head()==2 && pair.session.tail()==2);
        }
        {
            Pair pair;CHECK(pair.start(mode));
            const std::array<std::uint8_t,1> byte{7};
            CHECK(pair.producer.try_send(byte)==Status::ok && pair.producer.try_send(byte)==Status::ok);
            for(unsigned i=0;i<2;++i) {
                ipc::RecvLease lease;CHECK(pair.consumer.peek(lease)==Status::ok);
                CHECK(lease.defer()==Status::ok);
            }
            CHECK(pair.session.head()==0 && pair.consumer.deferred_count()==2);
            Status waiting=Status::system_error;
            const auto deadline=now_ns()+300000000ULL;
            std::thread consumer([&]{waiting=pair.consumer.wait_readable(deadline);});
            const std::array<std::uint8_t,1> next{33};
            const auto sent=pair.producer.send_until(next,deadline);
            consumer.join();
            CHECK(sent==Status::ok && waiting==Status::ok);
            CHECK(pair.consumer.deferred_count()==0 && pair.session.head()==2);
            std::array<std::uint8_t,1> received{};std::uint32_t length=0;
            CHECK(pair.consumer.try_recv(received,length)==Status::ok && received==next);
        }
        std::cout<<"PASS U12 mode="<<static_cast<unsigned>(mode)<<" producer_autoflush=OK consumer_autorelease=OK\n";
    }
    return true;
}

int fork_reader(int fd,const ipc::Generation& generation,int channel) {
    ipc::WaitOptions options{};options.wait_slice_ms=5000;options.pre_wait_sleep_ms=20;
    ipc::Consumer consumer;
    if(ipc::Consumer::open_fd(fd,generation,options,consumer)!=Status::ok) return 4;
    char ready='R';
    if(ipc::sys::send(channel,&ready,1,MSG_NOSIGNAL)!=1) return 4;
    char start=0;
    if(!packet(channel,&start,1,now_ns()+2000000000ULL) || start!='S') return 4;
    std::uint64_t count=0;
    Status last=Status::system_error;
    const auto deadline=now_ns()+15000000000ULL;
    for(;;) {
        std::array<std::uint8_t,8> bytes{};std::uint32_t length=0;
        last=consumer.recv_until(bytes,length,deadline);
        if(last!=Status::ok) break;
        if(length!=8 || ipc::test::get_le64(bytes)!=count || count>=200000) return 3;
        ++count;
    }
    const auto flushed=consumer.flush_release();
    const auto stats=consumer.wait_stats();
    const std::array<std::uint64_t,6> summary{static_cast<std::uint64_t>(last),count,
        stats.futex_waits,stats.late_ready,stats.slice_timeouts,stats.futex_eagain};
    if(ipc::sys::send(channel,summary.data(),sizeof(summary),MSG_NOSIGNAL)!=static_cast<ssize_t>(sizeof(summary))) return 4;
    return last==Status::end_of_stream && count==200000 && flushed==Status::ok ? 0 : 3;
}

bool fork_case(ipc::Notify mode) {
    ipc::Session session;
    CHECK(ipc::Session::create({2,64,mode,0,0},session)==Status::ok);
    int sockets[2]{-1,-1};
    CHECK(ipc::sys::socketpair(AF_UNIX,SOCK_SEQPACKET|SOCK_CLOEXEC,0,sockets)==0);
    ipc::UniqueFd parent_end{sockets[0]},child_end{sockets[1]};
    const auto parent_pid=ipc::sys::getpid();
    const auto pid=ipc::sys::fork();CHECK(pid>=0);
    if(pid==0) {
        if(ipc::sys::prctl_pdeathsig(SIGKILL)!=0 || ipc::sys::getppid()!=parent_pid) ipc::sys::exit(4);
        parent_end.reset();
        const int result=fork_reader(session.memfd(),session.generation(),child_end.get());
        child_end.reset();
        session=ipc::Session{};
        ipc::sys::exit(result);
    }
    Child child{pid,false};
    child_end.reset();
    ipc::Producer producer;ipc::WaitOptions options{};options.wait_slice_ms=5000;
    CHECK(ipc::Producer::open_fd(session.memfd(),session.generation(),options,producer)==Status::ok);
    char ready=0;
    CHECK(packet(parent_end.get(),&ready,1,now_ns()+2000000000ULL) && ready=='R');
    CHECK(session.set_state(ipc::State::running)==Status::ok);
    const char start='S';CHECK(ipc::sys::send(parent_end.get(),&start,1,MSG_NOSIGNAL)==1);
    const auto deadline=now_ns()+15000000000ULL;
    for(std::uint64_t i=0;i<200000;++i) {
        std::array<std::uint8_t,8> bytes{};ipc::test::put_le64(bytes,i);
        CHECK(producer.send_until(bytes,deadline)==Status::ok);
    }
    CHECK(producer.flush()==Status::ok && session.set_state(ipc::State::draining)==Status::ok);
    std::array<std::uint64_t,6> summary{};
    CHECK(packet(parent_end.get(),summary.data(),sizeof(summary),now_ns()+2000000000ULL));
    CHECK(child.clean_exit(now_ns()+2000000000ULL));
    const auto stats=producer.wait_stats();
    CHECK(summary[0]==static_cast<std::uint64_t>(Status::end_of_stream) && summary[1]==200000);
    CHECK(stats.futex_waits>0 && summary[2]>0 && stats.late_ready==0 && summary[3]==0);
    CHECK(stats.slice_timeouts==0 && summary[4]==0 && session.head()==200000 && session.tail()==200000);
    std::cout<<"PASS U15 mode="<<static_cast<unsigned>(mode)<<" count=200000 late_ready="<<stats.late_ready<<"/"<<summary[3]
        <<" futex_waits="<<stats.futex_waits<<"/"<<summary[2]<<" eagain="<<stats.futex_eagain<<"/"<<summary[5]
        <<" slice_timeouts="<<stats.slice_timeouts<<"/"<<summary[4]<<"\n";
    return true;
}
bool U15() {return fork_case(ipc::Notify::always) && fork_case(ipc::Notify::cond);}

bool U17() {
    // 依 scripts/ipc_pattern.py --spin-vectors 保存的 64 個固定輸入／結果。
    std::array<std::uint32_t,64> after{};after.fill(16);
    after[0]=128;after[1]=64;after[2]=32;
    constexpr std::array<std::uint32_t,15> rise_fall{8208,10160,12624,15472,16384,16384,
        8192,4096,2048,1024,512,256,128,64,32};
    for(std::size_t i=0;i<rise_fall.size();++i) after[31+i]=rise_fall[i];
    std::array<std::uint32_t,64> consumed{};
    consumed[31]=16384;consumed[32]=8000;consumed[33]=10000;consumed[34]=12000;
    consumed[35]=15000;consumed[36]=16384;
    ipc::detail::SpinState state{};
    std::uint32_t previous=256;
    for(std::size_t i=0;i<64;++i) {
        const auto limit=ipc::detail::spin_limit(state);
        CHECK(limit==((i==31 || i==63)?16384:previous));
        const bool satisfied=(i>=31 && i<=36) || i==63;
        ipc::detail::spin_feedback(state,satisfied,consumed[i]);
        CHECK(state.limit==after[i] && state.waits==i+1);
        previous=after[i];
    }
    std::cout<<"PASS U17 vectors=64 final_limit="<<state.limit<<"\n";
    return true;
}

bool controls() {
    int sockets[2]{-1,-1};
    CHECK(ipc::sys::socketpair(AF_UNIX,SOCK_SEQPACKET|SOCK_CLOEXEC,0,sockets)==0);
    ipc::UniqueFd control{sockets[0]},peer{sockets[1]};
    ipc::WaitOptions options{};options.control_fd=control.get();options.wait_slice_ms=5000;
    Pair pair;CHECK(pair.start(ipc::Notify::cond,2,{},options));
    const char input='K';CHECK(ipc::sys::send(peer.get(),&input,1,MSG_NOSIGNAL)==1);
    CHECK(pair.consumer.wait_readable(now_ns()+35000000ULL)==Status::timeout);
    char output=0;
    CHECK(ipc::sys::recv(control.get(),&output,1,MSG_DONTWAIT|MSG_TRUNC)==1 && output=='K');
    CHECK(ipc::sys::send(peer.get(),&input,0,MSG_NOSIGNAL)==0);
    CHECK(pair.consumer.wait_readable(now_ns()+35000000ULL)==Status::timeout);
    CHECK(ipc::sys::recv(control.get(),&output,1,MSG_DONTWAIT|MSG_TRUNC)==0);
    Status result=Status::system_error;
    std::thread closing([&]{(void)sleep_ns(30000000ULL);peer.reset();});
    const auto start=now_ns();
    result=pair.consumer.wait_readable(start+1000000000ULL);
    const auto elapsed=now_ns()-start;
    closing.join();
    CHECK(result==Status::peer_lost && elapsed<=150000000ULL);
    CHECK(atomic(pair.header().not_empty_waiters).load()==0);
    std::cout<<"PASS controls packet=preserved zero_packet=preserved peer_lost_ms="<<elapsed/1000000ULL<<"\n";
    return true;
}

volatile sig_atomic_t handled=0;
void signal_handler(int) {handled=handled+1;}
bool signal_deadline() {
    Pair pair;CHECK(pair.start(ipc::Notify::always));
    struct sigaction action{},previous{};
    action.sa_handler=signal_handler;
    (void)sigemptyset(&action.sa_mask);
    CHECK(ipc::sys::sigaction(SIGUSR1,&action,&previous)==0);
    handled=0;
    Status result=Status::system_error;
    std::uint64_t elapsed=0;
    std::atomic<bool> done{false};
    std::thread receiver([&]{
        std::array<std::uint8_t,8> out{};std::uint32_t length=0;
        const auto start=now_ns();
        result=pair.consumer.recv_until(out,length,start+200000000ULL);
        elapsed=now_ns()-start;done.store(true,std::memory_order_release);
    });
    unsigned sent=0;bool delivery=true;
    for(unsigned i=0;i<11;++i) {
        if(!sleep_ns(30000000ULL)) {delivery=false;break;}
        if(done.load(std::memory_order_acquire)) break;
        if(pthread_kill(receiver.native_handle(),SIGUSR1)!=0) {delivery=false;break;}
        ++sent;
    }
    receiver.join();
    const auto stats=pair.consumer.wait_stats();
    const bool restored=ipc::sys::sigaction(SIGUSR1,&previous,nullptr)==0;
    CHECK(delivery && restored && result==Status::timeout && sent>0 && handled>0 && stats.futex_eintr>0);
    CHECK(elapsed>=200000000ULL && elapsed<=400000000ULL);
    std::cout<<"PASS signal_deadline elapsed_ms="<<elapsed/1000000ULL<<" sent="<<sent
        <<" handled="<<handled<<" futex_eintr="<<stats.futex_eintr<<"\n";
    return true;
}

bool spurious() {
    Pair pair;CHECK(pair.start(ipc::Notify::cond));
    Status result=Status::system_error;
    const auto start=now_ns();
    std::thread receiver([&]{result=pair.consumer.wait_readable(start+120000000ULL);});
    int woke=0;
    while(now_ns()<start+60000000ULL && woke==0) {
        if(atomic(pair.header().not_empty_waiters).load(std::memory_order_acquire)!=0)
            woke=ipc::sys::futex_wake(&pair.header().not_empty_epoch,1);
        __builtin_ia32_pause();
    }
    receiver.join();
    CHECK(woke==1 && result==Status::timeout && now_ns()-start>=120000000ULL);
    CHECK(pair.session.head()==0 && pair.session.tail()==0);
    CHECK(pair.consumer.take_wait_wake() && !pair.consumer.take_wait_wake());
    CHECK(atomic(pair.header().not_empty_waiters).load()==0);
    std::cout<<"PASS spurious wake_count="<<woke<<" status=TIMEOUT marker=true,false\n";
    return true;
}

bool chaos_sequence() {
    ipc::Session session;
    CHECK(ipc::Session::create({2,64,ipc::Notify::poll,0,0},session)==Status::ok);
    ipc::detail::Endpoint endpoint;
    CHECK(ipc::Region::open_fd(session.memfd(),session.generation(),endpoint.region)==Status::ok);
    endpoint.role=ipc::Role::consumer;
    endpoint.options.chaos_enabled=true;endpoint.options.chaos_seed=1;
    ipc::detail::initialize_wait(endpoint);
    CHECK(endpoint.chaos_state==2092789425003139053ULL);
    const auto before=ipc::sys::count();
    for(unsigned i=0;i<128;++i) ipc::detail::hook(endpoint,ipc::detail::HookPoint::before_slot_read);
    CHECK(endpoint.chaos_state==13462145905490453932ULL && ipc::sys::count()==before+2);
    const auto final_state=endpoint.chaos_state;
    endpoint.options.chaos_enabled=false;
    for(unsigned i=0;i<128;++i) ipc::detail::hook(endpoint,ipc::detail::HookPoint::before_slot_read);
    CHECK(endpoint.chaos_state==final_state && ipc::sys::count()==before+2);
    std::cout<<"PASS chaos seed=1 role=2 hooks=128 final="<<final_state<<" sleeps=2 disabled=unchanged\n";
    return true;
}
bool wait_edges() {return controls() && signal_deadline() && spurious() && chaos_sequence();}

bool state_case(ipc::Notify mode,bool producer,ipc::State state,Status expected) {
    Pair pair;CHECK(pair.start(mode));
    const std::array<std::uint8_t,1> input{8};
    if(producer) CHECK(pair.producer.try_send(input)==Status::ok && pair.producer.try_send(input)==Status::ok);
    const auto ne=atomic(pair.header().not_empty_epoch).load();
    const auto nf=atomic(pair.header().not_full_epoch).load();
    const auto initial_calls=ipc::sys::count();
    Status waited=Status::system_error,operation=Status::system_error;
    std::thread waiting([&]{
        if(producer) {
            waited=pair.producer.wait_writable(now_ns()+2000000000ULL);
            if(waited==Status::ok) operation=pair.producer.try_send(input);
        } else {
            waited=pair.consumer.wait_readable(now_ns()+2000000000ULL);
            std::array<std::uint8_t,1> output{};std::uint32_t length=0;
            if(waited==Status::ok) operation=pair.consumer.try_recv(output,length);
        }
    });
    auto& flag=producer?pair.header().not_full_waiters:pair.header().not_empty_waiters;
    const auto deadline=now_ns()+1000000000ULL;
    bool registered=false;
    while(now_ns()<deadline) {
        registered=ipc::sys::count()>initial_calls &&
            (mode!=ipc::Notify::cond || atomic(flag).load(std::memory_order_acquire)==1);
        if(registered) break;
        __builtin_ia32_pause();
    }
    const auto changed=state==ipc::State::aborted ? pair.session.abort(77) : pair.session.set_state(state);
    waiting.join();
    CHECK(registered && changed==Status::ok && waited==Status::ok && operation==expected);
    CHECK(atomic(pair.header().not_empty_epoch).load()==ne+1 && atomic(pair.header().not_full_epoch).load()==nf+1);
    CHECK(atomic(pair.header().not_empty_waiters).load()==0 && atomic(pair.header().not_full_waiters).load()==0);
    const auto stats=producer?pair.producer.wait_stats():pair.consumer.wait_stats();
    CHECK(stats.futex_waits>0);
    if(state==ipc::State::aborted) CHECK(atomic(pair.header().abort_reason).load()==77);
    std::cout<<"PASS state_wait mode="<<static_cast<unsigned>(mode)<<" role="<<(producer?"producer":"consumer")
        <<" state="<<static_cast<unsigned>(state)<<" status="<<static_cast<int>(operation)
        <<" futex_waits="<<stats.futex_waits<<" eagain="<<stats.futex_eagain<<"\n";
    return true;
}
bool state_wait() {
    for(const auto mode:{ipc::Notify::always,ipc::Notify::cond}) {
        if(!state_case(mode,false,ipc::State::draining,Status::end_of_stream)
            || !state_case(mode,false,ipc::State::aborted,Status::session_aborted)
            || !state_case(mode,true,ipc::State::stopping,Status::shutting_down)
            || !state_case(mode,true,ipc::State::aborted,Status::session_aborted)) return false;
    }
    return true;
}
} // namespace

int main(int argc,char** argv) {
    if(argc!=2) {std::cerr<<"ERROR: expected one test ID\n";return 1;}
    struct Test {std::string_view name;bool(*run)();};
    const std::array tests{Test{"U11",U11},Test{"U12",U12},Test{"U15",U15},Test{"U17",U17},
        Test{"wait_edges",wait_edges},Test{"state_wait",state_wait}};
    for(const auto& test:tests) if(test.name==argv[1]) {
        if(!test.run()) return 1;
        std::cout<<"PASS "<<test.name<<"\n";return 0;
    }
    std::cerr<<"ERROR: unknown test ID\n";return 1;
}
