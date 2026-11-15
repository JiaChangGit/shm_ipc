#include "runtime.hpp"
#include "system.hpp"

#include <array>
#include <cerrno>
#include <cinttypes>
#include <cstdio>
#include <fcntl.h>
#include <limits>
#include <memory>
#include <signal.h>
#include <string>
#include <sys/socket.h>
#include <sys/wait.h>
#include <vector>

namespace ipc::runtime {
namespace {
constexpr std::uint64_t second=1000000000ULL;
constexpr std::uint64_t millisecond=1000000ULL;
volatile sig_atomic_t stop_requested=0;

enum class Reason : std::uint32_t {
    none=0,worker_exit=1,worker_fatal=2,startup_timeout=3,watchdog=4,
    signal=5,exit_timeout=6,internal=7
};

void on_signal(int) noexcept { stop_requested=1; }

class SignalScope {
    std::array<struct sigaction,3> previous_{};
    std::size_t installed_=0;
    static constexpr std::array<int,3> numbers_{SIGPIPE,SIGINT,SIGTERM};
public:
    bool install() noexcept {
        struct sigaction action{};
        (void)::sigemptyset(&action.sa_mask);
        for(std::size_t i=0;i<numbers_.size();++i) {
            action.sa_handler=i==0?SIG_IGN:on_signal;
            if(sys::sigaction(numbers_[i],&action,&previous_[i])!=0) return false;
            ++installed_;
        }
        return true;
    }
    ~SignalScope() {
        while(installed_!=0) {
            --installed_;
            (void)sys::sigaction(numbers_[installed_],&previous_[installed_],nullptr);
        }
    }
};

struct CloseStream { void operator()(std::FILE* file) const noexcept { if(file) (void)std::fclose(file); } };
using Stream=std::unique_ptr<std::FILE,CloseStream>;

bool close_output(Stream& stream) noexcept
{
    const bool clean=std::ferror(stream.get())==0;
    const int result=std::fclose(stream.release());
    return clean && result==0;
}

std::uint64_t after(std::uint64_t now,std::uint64_t duration) noexcept
{
    return duration>std::numeric_limits<std::uint64_t>::max()-now
        ? std::numeric_limits<std::uint64_t>::max() : now+duration;
}

bool make_directories(const std::string& directory)
{
    if(directory.empty()) { errno=EINVAL; return false; }
    std::string component=directory;
    for(std::size_t i=1;i<component.size();++i) {
        if(component[i]!='/') continue;
        component[i]='\0';
        const int result=sys::mkdir(component.c_str(),0700);
        component[i]='/';
        if(result!=0 && errno!=EEXIST) return false;
    }
    return sys::mkdir(component.c_str(),0700)==0 || errno==EEXIST;
}

struct ChildReport {
    pid_t pid=0;
    std::string_view executable;
    int wait_status=0;
    bool reaped=false,status_known=false;
    rusage usage{};
};

class Child {
    pid_t pid_=0;
    UniqueFd control_;
    std::string_view executable_;
    int wait_status_=0;
    bool reaped_=false,status_known_=false;
    rusage usage_{};
public:
    bool attached=false,done=false,eof=false;
    Child()=default;
    Child(const Child&)=delete;
    Child& operator=(const Child&)=delete;
    ~Child() { terminate_and_reap(); }
    [[nodiscard]] int fd() const noexcept { return control_.get(); }
    [[nodiscard]] pid_t pid() const noexcept { return pid_; }
    [[nodiscard]] bool gone() const noexcept { return pid_<=0 || reaped_; }
    [[nodiscard]] bool clean_exit() const noexcept {
        return reaped_ && status_known_ && WIFEXITED(wait_status_) && WEXITSTATUS(wait_status_)==0;
    }
    void close_control() noexcept { control_.reset(); }

    bool spawn(const Options& options,const Session& session,std::uint32_t index,
               ProcessRole role,pid_t controller_pid) {
        executable_=role==ProcessRole::producer?options.producer_exe:options.consumer_exe;
        std::array<char,33> generation{};
        constexpr char hex[]="0123456789abcdef";
        for(std::size_t i=0;i<session.generation().size();++i) {
            const auto value=session.generation()[i];
            generation[2*i]=hex[value>>4U];
            generation[2*i+1]=hex[value&15U];
        }
        std::array<char,32> parent_text{},index_text{};
        (void)std::snprintf(parent_text.data(),parent_text.size(),"%ld",static_cast<long>(controller_pid));
        (void)std::snprintf(index_text.data(),index_text.size(),"%" PRIu32,index);
        const char* role_text=role==ProcessRole::producer?"producer":"consumer";
        // 所有字串與 argv 配置都在 fork 前完成，child 只進行 fd 配線與 exec。
        std::vector<char*> arguments;
        arguments.reserve(options.original_argv.size()+9);
        auto add=[&](const char* value) { arguments.push_back(const_cast<char*>(value)); };
        add(executable_.data());add("worker");add("--role");add(role_text);
        add("--generation");add(generation.data());add("--parent-pid");add(parent_text.data());
        add("--session-index");add(index_text.data());
        for(std::size_t i=2;i<options.original_argv.size();++i) arguments.push_back(options.original_argv[i]);
        arguments.push_back(nullptr);
        int sockets[2]{-1,-1};
        if(sys::socketpair(AF_UNIX,SOCK_SEQPACKET|SOCK_CLOEXEC,0,sockets)!=0) return false;
        UniqueFd parent{sockets[0]},worker{sockets[1]};
        UniqueFd worker_copy{sys::fcntl(worker.get(),F_DUPFD_CLOEXEC,10)};
        if(worker_copy.get()<0) return false;
        UniqueFd memory_copy{sys::fcntl(session.memfd(),F_DUPFD_CLOEXEC,10)};
        if(memory_copy.get()<0) return false;
        const pid_t created=sys::fork();
        if(created<0) return false;
        if(created==0) {
            sys::set_crash(0);
            if(sys::dup2(worker_copy.get(),3)<0 || sys::dup2(memory_copy.get(),4)<0) sys::exit(4);
            (void)sys::execv(executable_.data(),arguments.data());
            sys::exit(4);
        }
        pid_=created;
        control_=std::move(parent);
        // parent 不保留 child 端；其他暫存 fd 由本作用域立即關閉。
        worker.reset();
        return true;
    }

    bool reap(bool blocking=false) noexcept {
        if(gone()) return true;
        const auto result=sys::wait4(pid_,&wait_status_,blocking?0:WNOHANG,&usage_);
        if(result==pid_) { reaped_=true; status_known_=true; return true; }
        if(result==0) return true;
        // 已不再是可回收的 child 時，不再對可能被重用的 pid 發出 kill。
        if(errno==ECHILD) reaped_=true;
        return false;
    }

    void terminate_and_reap() noexcept {
        if(!gone()) {
            (void)reap();
            if(!gone()) {
                (void)sys::kill(pid_,SIGKILL);
                (void)reap(true);
            }
        }
        control_.reset();
    }

    Reason receive(bool startup,ProcessRole role,bool producer_is_done) noexcept {
        if(fd()<0) return Reason::none;
        for(;;) {
            Frame frame;
            const int received=recv_frame(fd(),frame,MSG_DONTWAIT);
            if(received<0) {
                if(errno==EAGAIN || errno==EWOULDBLOCK) return Reason::none;
                return errno==EPROTO?Reason::worker_fatal:Reason::internal;
            }
            if(received==0) {
                eof=true;
                close_control();
                return done?Reason::none:Reason::worker_exit;
            }
            if(frame.type==fatal || frame.code!=0) return Reason::worker_fatal;
            if(startup) {
                if(frame.type!=runtime::attached || attached) return Reason::worker_fatal;
                attached=true;
            } else {
                const auto expected=role==ProcessRole::producer?producer_done:consumer_done;
                if(frame.type!=expected || done || (role==ProcessRole::consumer && !producer_is_done))
                    return Reason::worker_fatal;
                done=true;
            }
        }
    }

    void discard_one() noexcept {
        if(fd()<0) return;
        Frame frame;
        const int result=recv_frame(fd(),frame,MSG_DONTWAIT);
        if(result==0 || (result<0 && errno!=EAGAIN && errno!=EWOULDBLOCK)) close_control();
    }
    [[nodiscard]] ChildReport report() const noexcept {
        return {pid_,executable_,wait_status_,reaped_,status_known_,usage_};
    }
};

struct SessionReport {
    std::uint32_t index=0,stride=0;
    Reason reason=Reason::none;
    std::size_t size=0;
    std::uint64_t head=0,tail=0,wall_ns=0;
    std::array<ChildReport,2> children{};
};

class SessionRun {
    const Options& options_;
    std::uint32_t index_;
    pid_t parent_;
    Session session_;
    std::array<Child,2> children_;
    Reason reason_=Reason::none;
    bool finished_=false;
    [[nodiscard]] bool all_gone() const noexcept { return children_[0].gone() && children_[1].gone(); }
    [[nodiscard]] int poll_children(int timeout) noexcept {
        std::array<pollfd,2> events{};
        for(std::size_t i=0;i<events.size();++i)
            events[i]={children_[i].fd(),static_cast<short>(POLLIN|POLLRDHUP),0};
        return sys::poll(events.data(),events.size(),timeout);
    }
    [[nodiscard]] bool crash_matches(std::string_view point) const noexcept {
        return index_==0 && options_.crash_enabled && options_.crash_role==ProcessRole::controller
            && options_.crash_point==point;
    }
    bool crash_point(std::string_view point) noexcept {
        if(!crash_matches(point)) return true;
        if(!sleep_ns(options_.crash_n*millisecond)) return false;
        if(sys::kill(parent_,SIGKILL)!=0) return false;
        sys::exit(4);
    }
    bool write_live() {
        const auto destination=options_.out_dir+"/live.json";
        const auto temporary=destination+".tmp";
        Stream file{std::fopen(temporary.c_str(),"we")};
        if(!file) return false;
        const bool wrote=std::fprintf(file.get(),"{\"controller_pid\":%ld,\"producer_pid\":%ld,\"consumer_pid\":%ld}\n",
            static_cast<long>(parent_),static_cast<long>(children_[0].pid()),static_cast<long>(children_[1].pid()))>=0;
        const bool closed=close_output(file);
        return wrote && closed && sys::rename(temporary.c_str(),destination.c_str())==0;
    }
    void abort_session(Reason reason) noexcept {
        reason_=reason;
        if(session_.data()!=nullptr) (void)session_.abort(static_cast<std::uint32_t>(reason));
        const auto began=now_ns();
        const auto limit=after(began,2*second);
        while(!all_gone() && began!=0) {
            const auto current=now_ns();
            if(current==0 || current>=limit) break;
            for(auto& child:children_) {
                child.discard_one();
                (void)child.reap();
            }
            if(!all_gone()) (void)poll_children(10);
        }
        for(auto& child:children_) child.terminate_and_reap();
    }

    void loop(std::uint64_t session_start) {
        if(index_>0) sys::set_crash(0);
        if(Session::create(options_.config,session_)!=Status::ok) { reason_=Reason::internal; return; }
        session_.set_epochs(options_.initial_epoch);
        if(!crash_point("AFTER_CREATE")) { reason_=Reason::internal; return; }
        if(!children_[0].spawn(options_,session_,index_,ProcessRole::producer,parent_)
            || !children_[1].spawn(options_,session_,index_,ProcessRole::consumer,parent_)
            || !write_live()) { reason_=Reason::internal; return; }
        if(!crash_point("AFTER_SPAWN")) { reason_=Reason::internal; return; }
        const auto attach_start=now_ns();
        if(attach_start==0) { reason_=Reason::internal; return; }
        const auto attach_limit=after(attach_start,5*second);
        std::uint64_t running_start=0,exit_limit=0;
        bool running=false,stopped=false,measuring=false,stopping=false;
        for(;;) {
            const auto current=now_ns();
            if(current==0) { reason_=Reason::internal; return; }
            if(stop_requested) { reason_=Reason::signal; return; }
            if(options_.watchdog_ns!=0 && current-session_start>=options_.watchdog_ns) {
                reason_=Reason::watchdog; return;
            }
            for(std::size_t i=0;i<children_.size();++i) {
                auto& child=children_[i];
                const bool was_done=child.done;
                const auto role=i==0?ProcessRole::producer:ProcessRole::consumer;
                const auto received=child.receive(!running,role,children_[0].done);
                if(received!=Reason::none) { reason_=received; return; }
                if(child.eof) {
                    if(!child.reap()) { reason_=Reason::internal; return; }
                    if(child.gone() && !child.clean_exit()) { reason_=Reason::worker_exit; return; }
                }
                if(!was_done && child.done) {
                    const auto next=i==0?State::draining:State::stopped;
                    if(session_.set_state(next)!=Status::ok) { reason_=Reason::internal; return; }
                    if(i==0) {
                        if(!crash_point("DRAINING")) { reason_=Reason::internal; return; }
                    } else {
                        stopped=true;
                        const auto stop_time=now_ns();
                        if(stop_time==0) { reason_=Reason::internal; return; }
                        exit_limit=after(stop_time,5*second);
                    }
                }
            }
            if(!running && children_[0].attached && children_[1].attached) {
                if(!crash_point("AFTER_ATTACHED")) { reason_=Reason::internal; return; }
                session_.set_bench_phase(options_.duration_mode?0U:1U);
                if(session_.set_state(State::running)!=Status::ok) { reason_=Reason::internal; return; }
                running_start=now_ns();
                if(running_start==0 || !send_frame(children_[0].fd(),start,0,0)
                    || !send_frame(children_[1].fd(),start,0,0)) { reason_=Reason::internal; return; }
                running=true;
            }
            if(!running && current>=attach_limit) { reason_=Reason::startup_timeout; return; }
            if(running && current>=running_start) {
                const auto elapsed=current-running_start;
                if(crash_matches("RUNNING") && elapsed>=options_.crash_n*millisecond) {
                    if(sys::kill(parent_,SIGKILL)!=0) { reason_=Reason::internal; return; }
                    sys::exit(4);
                }
                if(options_.duration_mode) {
                    if(!measuring && elapsed>=options_.warmup_ns) {
                        session_.set_bench_phase(1);
                        measuring=true;
                    }
                    if(!stopping && elapsed>=options_.warmup_ns+options_.duration_ns) {
                        session_.set_bench_phase(2);
                        if(session_.set_state(State::stopping)!=Status::ok) { reason_=Reason::internal; return; }
                        stopping=true;
                    }
                }
            }
            if(stopped && all_gone() && children_[0].eof && children_[1].eof) return;
            if(stopped && current>=exit_limit) { reason_=Reason::exit_timeout; return; }
            if(poll_children(10)<0) { reason_=Reason::internal; return; }
        }
    }

public:
    SessionRun(const Options& options,std::uint32_t index,pid_t parent) noexcept
        : options_(options),index_(index),parent_(parent) {}
    ~SessionRun() { if(!finished_) abort_session(Reason::internal); }
    SessionReport run() {
        SessionReport result;
        result.index=index_;
        const auto began=now_ns();
        if(began==0 || layout_size(options_.config,result.stride,result.size)!=Status::ok)
            reason_=Reason::internal;
        else {
            try { loop(began); }
            catch(...) { reason_=Reason::internal; }
        }
        if(reason_!=Reason::none) abort_session(reason_);
        for(auto& child:children_) child.close_control();
        result.reason=reason_;
        if(session_.data()!=nullptr) { result.head=session_.head(); result.tail=session_.tail(); }
        for(std::size_t i=0;i<children_.size();++i) result.children[i]=children_[i].report();
        session_=Session{};
        const auto ended=now_ns();
        if(ended==0 && result.reason==Reason::none) result.reason=Reason::internal;
        result.wall_ns=began!=0 && ended>=began?ended-began:0;
        finished_=true;
        return result;
    }
};

void write_child(std::FILE* file,const ChildReport& child) noexcept
{
    const bool exited=child.status_known && WIFEXITED(child.wait_status);
    const bool signaled=child.status_known && WIFSIGNALED(child.wait_status);
    const char* kind=child.pid<=0?"not_started":exited?"exit":signaled?"signal":"unknown";
    const auto user=static_cast<std::uint64_t>(child.usage.ru_utime.tv_sec)*1000000ULL
        +static_cast<std::uint64_t>(child.usage.ru_utime.tv_usec);
    const auto system=static_cast<std::uint64_t>(child.usage.ru_stime.tv_sec)*1000000ULL
        +static_cast<std::uint64_t>(child.usage.ru_stime.tv_usec);
    std::fprintf(file,"{\"pid\":%ld,\"exe\":",static_cast<long>(child.pid));
    json_string(file,child.executable);
    std::fprintf(file,",\"exit_kind\":\"%s\",\"exit_code\":%d,\"signal\":%d,"
        "\"utime_us\":%" PRIu64 ",\"stime_us\":%" PRIu64 ",\"nvcsw\":%ld,\"nivcsw\":%ld,\"maxrss_kb\":%ld}",
        kind,exited?WEXITSTATUS(child.wait_status):0,signaled?WTERMSIG(child.wait_status):0,
        static_cast<std::uint64_t>(user),static_cast<std::uint64_t>(system),
        child.usage.ru_nvcsw,child.usage.ru_nivcsw,child.usage.ru_maxrss);
}

bool write_report(const Options& options,const std::vector<SessionReport>& sessions,int fd_start,int fd_end)
{
    Stream file{std::fopen((options.out_dir+"/controller.json").c_str(),"we")};
    if(!file) return false;
    std::fputs("{\"engine\":\"cpp\",\"argv\":[",file.get());
    for(std::size_t i=0;i<options.original_argv.size();++i) {
        if(i) std::fputc(',',file.get());
        json_string(file.get(),options.original_argv[i]);
    }
    std::fprintf(file.get(),"],\"fds_at_start\":%d,\"fds_at_end\":%d,\"sys_calls\":%" PRIu64 ",\"sessions\":[",
        fd_start,fd_end,sys::count());
    const char* notify=options.config.notify==Notify::poll?"poll":options.config.notify==Notify::cond?"cond":"always";
    for(std::size_t i=0;i<sessions.size();++i) {
        if(i) std::fputc(',',file.get());
        const auto& session=sessions[i];
        std::fprintf(file.get(),"{\"index\":%" PRIu32 ",\"result\":\"%s\",\"abort_reason\":%" PRIu32
            ",\"capacity\":%" PRIu32 ",\"max_payload\":%" PRIu32 ",\"slot_stride\":%" PRIu32
            ",\"shm_bytes\":%zu,\"notify\":\"%s\",\"initial_position\":%" PRIu64
            ",\"head_final\":%" PRIu64 ",\"tail_final\":%" PRIu64 ",\"wall_ms\":%.3f,\"producer\":",
            session.index,session.reason==Reason::none?"OK":"ABORTED",static_cast<std::uint32_t>(session.reason),
            options.config.capacity,options.config.max_payload,session.stride,session.size,notify,
            options.config.initial_position,session.head,session.tail,static_cast<double>(session.wall_ns)/1000000.0);
        write_child(file.get(),session.children[0]);
        std::fputs(",\"consumer\":",file.get());
        write_child(file.get(),session.children[1]);
        std::fputc('}',file.get());
    }
    std::fputs("]}\n",file.get());
    return close_output(file);
}
} // namespace

int controller(const Options& options)
{
    sys::set_crash(options.syscall_crash_enabled && options.syscall_crash_role==ProcessRole::controller
        ?options.syscall_crash_n:0);
    stop_requested=0;
    SignalScope signals;
    if(!signals.install()) { std::fputs("ERROR: cannot install controller signals\n",stderr); return 4; }
    const int fd_start=sys::count_fds();
    const pid_t parent=sys::getpid();
    try {
        if(fd_start<0 || !make_directories(options.out_dir)) {
            std::fputs("ERROR: cannot prepare controller output\n",stderr);return 4;
        }
        std::vector<SessionReport> results;
        results.reserve(options.sessions);
        bool aborted=false;
        for(std::uint32_t index=0;index<options.sessions;++index) {
            SessionRun run(options,index,parent);
            results.push_back(run.run());
            if(results.back().reason!=Reason::none) aborted=true;
        }
        const int fd_end=sys::count_fds();
        if(fd_end<0 || !write_report(options,results,fd_start,fd_end)) {
            std::fputs("ERROR: cannot write controller report\n",stderr);return 4;
        }
        std::printf("RESULT status=%s sessions=%" PRIu32 " out=%s\n",aborted?"ABORTED":"OK",
                    options.sessions,options.out_dir.c_str());
        return aborted?2:0;
    } catch(...) {
        std::fputs("ERROR: controller allocation or output failed\n",stderr);
        return 4;
    }
}
} // namespace ipc::runtime
