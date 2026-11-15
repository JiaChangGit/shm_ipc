#include "runtime.hpp"
#include "selftest.hpp"
#include "system.hpp"

#include <array>
#include <cerrno>
#include <cinttypes>
#include <cstring>
#include <limits>
#include <sys/socket.h>
#include <type_traits>

namespace ipc::runtime {
namespace {
constexpr std::uint64_t ns_per_second=1000000000ULL;
constexpr std::uint64_t control_slice=50000000ULL;
struct Statistics {
    std::uint64_t count=0,bytes=0,first_seq=0,last_seq=0;
    std::uint64_t gaps=0,dups=0,corrupt=0,len_errors=0;
    std::uint64_t first_timeout_ns=0,rate_lag=0;
    std::uint64_t measure_count=0,measure_bytes=0,measure_start=0,measure_end=0;
    std::array<std::uint64_t,496> latency{},after_wait{};
    std::uint64_t ts_negative=0;
    std::uint32_t last_phase=0;
    bool phase_seen=false,timeout_seen=false;
};

std::uint64_t deadline_after(std::uint64_t now,std::uint64_t duration) noexcept
{
    return duration>std::numeric_limits<std::uint64_t>::max()-now
        ? std::numeric_limits<std::uint64_t>::max():now+duration;
}

void empty_handler(int) {}

bool signals() noexcept
{
    struct sigaction action{};
    (void)::sigemptyset(&action.sa_mask);
    action.sa_handler=SIG_IGN;
    if (sys::sigaction(SIGPIPE,&action,nullptr)!=0) return false;
    action.sa_handler=empty_handler;
    return sys::sigaction(SIGUSR1,&action,nullptr)==0;
}

Status check_control() noexcept
{
    pollfd channel{3,POLLIN|POLLRDHUP,0};
    if (sys::poll(&channel,1,0)<0 || (channel.revents&POLLNVAL)!=0) return Status::system_error;
    if ((channel.revents&(POLLHUP|POLLRDHUP|POLLERR))!=0) return Status::peer_lost;
    return (channel.revents&POLLIN)!=0?Status::protocol_error:Status::ok;
}

template<class Port> Status check_state(Port& port) noexcept
{
    const auto state=detail::RuntimeAccess::state(port);
    if (state==static_cast<std::uint32_t>(State::aborted)) return Status::session_aborted;
    if constexpr (std::is_same_v<Port,Producer>) {
        if (state==static_cast<std::uint32_t>(State::stopping)) return Status::shutting_down;
        if (state!=static_cast<std::uint32_t>(State::running)) return Status::invalid_state;
    } else {
        if (state!=static_cast<std::uint32_t>(State::running)
            && state!=static_cast<std::uint32_t>(State::stopping)
            && state!=static_cast<std::uint32_t>(State::draining)) return Status::invalid_state;
    }
    return check_control();
}

template<class Port> Status pause_until(Port& port,std::uint64_t deadline) noexcept
{
    for (;;) {
        const auto status=check_state(port);
        if (status!=Status::ok) return status;
        const auto now=now_ns();
        if (now==0) return Status::system_error;
        if (now>=deadline) return Status::ok;
        const auto next=deadline-now>control_slice?now+control_slice:deadline;
        const timespec time{static_cast<time_t>(next/ns_per_second),
                            static_cast<long>(next%ns_per_second)};
        if (sys::clock_nanosleep(CLOCK_MONOTONIC,TIMER_ABSTIME,&time,nullptr)!=0)
            return Status::system_error;
    }
}

template<class Port> Status pause_for(Port& port,std::uint64_t duration) noexcept
{
    const auto now=now_ns();
    return now==0?Status::system_error:pause_until(port,deadline_after(now,duration));
}

template<class Port> Status await_start(Port& port) noexcept
{
    const auto started=now_ns();
    if (started==0) return Status::system_error;
    const auto deadline=deadline_after(started,10000000000ULL);
    for (;;) {
        const auto state=detail::RuntimeAccess::state(port);
        if (state==static_cast<std::uint32_t>(State::aborted)) return Status::session_aborted;
        const auto now=now_ns();
        if (now==0) return Status::system_error;
        if (now>=deadline) return Status::timeout;
        const auto remaining_ms=(deadline-now+999999ULL)/1000000ULL;
        pollfd channel{3,POLLIN|POLLRDHUP,0};
        const int timeout=remaining_ms>50?50:static_cast<int>(remaining_ms);
        if (sys::poll(&channel,1,timeout)<0 || (channel.revents&POLLNVAL)!=0)
            return Status::system_error;
        if ((channel.revents&POLLIN)!=0) {
            Frame frame;
            const auto result=recv_frame(3,frame,MSG_DONTWAIT);
            if (result==0) return Status::peer_lost;
            if (result<0) return errno==EPROTO?Status::protocol_error:Status::system_error;
            if (frame.type!=start || frame.code!=0 || frame.arg!=0) return Status::protocol_error;
            const auto current=detail::RuntimeAccess::state(port);
            if (current==static_cast<std::uint32_t>(State::aborted)) return Status::session_aborted;
            bool valid=current==static_cast<std::uint32_t>(State::running)
                || current==static_cast<std::uint32_t>(State::stopping);
            if constexpr (std::is_same_v<Port,Consumer>)
                valid=valid || current==static_cast<std::uint32_t>(State::draining);
            return valid?Status::ok:Status::protocol_error;
        }
        if ((channel.revents&(POLLHUP|POLLRDHUP|POLLERR))!=0) return Status::peer_lost;
    }
}

bool same_config(const Config& actual,const Config& supplied) noexcept
{
    return actual.capacity==supplied.capacity && actual.max_payload==supplied.max_payload
        && actual.notify==supplied.notify && actual.flags==supplied.flags
        && actual.initial_position==supplied.initial_position;
}

template<class Port> void configure_injection(Port& port,const Options& options) noexcept
{
    if (options.session_index!=0 || !options.crash_enabled || options.crash_role!=options.role) return;
    constexpr std::array points{
        std::pair{"BEFORE_SLOT_WRITE",detail::HookPoint::before_slot_write},
        std::pair{"BEFORE_TAIL_PUBLISH",detail::HookPoint::before_tail_publish},
        std::pair{"AFTER_TAIL_PUBLISH",detail::HookPoint::after_tail_publish},
        std::pair{"BEFORE_SLOT_READ",detail::HookPoint::before_slot_read},
        std::pair{"BEFORE_HEAD_RELEASE",detail::HookPoint::before_head_release},
        std::pair{"AFTER_HEAD_RELEASE",detail::HookPoint::after_head_release},
        std::pair{"AFTER_WAKE",detail::HookPoint::after_wake},
        std::pair{"BEFORE_WAIT",detail::HookPoint::before_wait}};
    for (const auto& [name,point]:points) {
        if (options.crash_point==name) {
            detail::RuntimeAccess::set_crash(port,point,options.crash_n);
            return;
        }
    }
}

void timeout_observed(Statistics& statistics,std::uint64_t started) noexcept
{
    if (!statistics.timeout_seen) {
        statistics.timeout_seen=true;
        const auto now=now_ns();
        statistics.first_timeout_ns=now>=started?now-started:0;
    }
}

template<class Port> Status await_queue(Port& port,const Options& options,Statistics& statistics) noexcept
{
    for (;;) {
        const auto started=now_ns();
        if (started==0) return Status::system_error;
        const auto deadline=deadline_after(started,options.op_timeout_ns);
        Status status;
        if constexpr (std::is_same_v<Port,Producer>) status=port.wait_writable(deadline);
        else status=port.wait_readable(deadline);
        if (status!=Status::timeout) return status;
        timeout_observed(statistics,started);
    }
}

template<class Port> Status measure(Port& port,Statistics& statistics,std::uint32_t length,bool& sample) noexcept
{
    const auto phase=port.bench_phase();
    if (!statistics.phase_seen || phase!=statistics.last_phase) {
        const auto now=now_ns();
        if (now==0) return Status::system_error;
        if (phase==1) statistics.measure_start=now;
        else if (statistics.phase_seen && statistics.last_phase==1) statistics.measure_end=now;
        statistics.phase_seen=true;
        statistics.last_phase=phase;
    }
    sample=phase==1;
    if (sample) {
        ++statistics.measure_count;
        statistics.measure_bytes+=length;
    }
    return Status::ok;
}

void counted(Statistics& statistics,std::uint64_t sequence,std::uint32_t length) noexcept
{
    if (statistics.count==0) statistics.first_seq=sequence;
    statistics.last_seq=sequence;
    ++statistics.count;
    statistics.bytes+=length;
}

Status produce(Producer& port,const Options& options,Statistics& statistics) noexcept
{
    std::array<std::uint8_t,payload_max> private_buffer{};
    const auto& config=port.config();
    if (test::pattern_fill(private_buffer,options.seed,config.initial_position,
                           config.max_payload,false)!=config.max_payload) return Status::system_error;
    const auto schedule_start=now_ns();
    if (schedule_start==0) return Status::system_error;
    std::uint64_t last_control=0;
    while (options.duration_mode || statistics.count<options.messages) {
        const auto now=now_ns();
        if (now==0) return Status::system_error;
        if (now-last_control>=control_slice) {
            const auto status=check_state(port);
            if (status!=Status::ok) return status;
            last_control=now;
        }
        if (statistics.count>=std::numeric_limits<std::uint64_t>::max()-config.initial_position)
            return Status::invalid_argument;
        if (options.rate!=0) {
            const long double offset=static_cast<long double>(statistics.count)*ns_per_second/options.rate;
            if (offset>static_cast<long double>(std::numeric_limits<std::uint64_t>::max()-schedule_start))
                return Status::invalid_argument;
            const auto scheduled=schedule_start+static_cast<std::uint64_t>(offset);
            if (statistics.count!=0 && now>scheduled) ++statistics.rate_lag;
            else {
                const auto status=pause_until(port,scheduled);
                if (status!=Status::ok) return status;
            }
        }
        const auto sequence=config.initial_position+statistics.count;
        const auto length=test::pattern_length(options.seed,sequence,config.max_payload,options.varlen);
        Status status;
        if (!options.lease && options.batch==1 && !options.latency) {
            if (options.perf) test::put_le64(private_buffer,sequence);
            else if (test::pattern_fill(private_buffer,options.seed,sequence,config.max_payload,options.varlen)!=length)
                return Status::system_error;
            for (;;) {
                const auto started=now_ns();
                if (started==0) return Status::system_error;
                status=port.send_until(std::span<const std::uint8_t>{private_buffer}.first(length),
                                       deadline_after(started,options.op_timeout_ns));
                if (status!=Status::timeout) break;
                timeout_observed(statistics,started);
            }
        } else {
            SendLease lease;
            for (;;) {
                status=port.claim(lease);
                if (status!=Status::would_block) break;
                status=await_queue(port,options,statistics);
                if (status!=Status::ok) return status;
            }
            if (status==Status::ok) {
                auto shared=lease.bytes();
                if (options.lease && !options.perf) {
                    if (test::pattern_fill(shared,options.seed,sequence,config.max_payload,options.varlen)!=length)
                        return Status::system_error;
                } else {
                    if (options.perf) test::put_le64(private_buffer,sequence);
                    else if (test::pattern_fill(private_buffer,options.seed,sequence,config.max_payload,options.varlen)!=length)
                        return Status::system_error;
                    std::memcpy(shared.data(),private_buffer.data(),length);
                }
                if (options.latency) {
                    const auto timestamp=now_ns();
                    if (timestamp==0) return Status::system_error;
                    test::put_le64(shared.subspan(8,8),timestamp);
                }
                status=lease.stage(length);
                if (status==Status::ok && port.staged_count()>=options.batch) status=port.flush();
            }
        }
        if (status!=Status::ok) return status;
        counted(statistics,sequence,length);
        bool sample=false;
        status=measure(port,statistics,length,sample);
        if (status!=Status::ok) return status;
        if (options.producer_delay_us!=0 && statistics.count%options.producer_delay_every==0) {
            status=pause_for(port,options.producer_delay_us*1000ULL);
            if (status!=Status::ok) return status;
        }
        if (options.burst!=0 && statistics.count%options.burst==0) {
            status=pause_for(port,options.burst_gap_us*1000ULL);
            if (status!=Status::ok) return status;
        }
    }
    return Status::ok;
}

Status verify(const Options& options,Statistics& statistics,std::span<const std::uint8_t> bytes,
              std::uint64_t& sequence) noexcept
{
    if (bytes.size()<16) { ++statistics.len_errors; return Status::protocol_error; }
    if (statistics.count>=std::numeric_limits<std::uint64_t>::max()-options.config.initial_position) {
        ++statistics.gaps;
        return Status::protocol_error;
    }
    const auto expected=options.config.initial_position+statistics.count;
    sequence=test::get_le64(bytes.first(8));
    if (sequence>expected) ++statistics.gaps;
    else if (sequence<expected) ++statistics.dups;
    const auto length=test::pattern_length(options.seed,expected,options.config.max_payload,options.varlen);
    if (bytes.size()!=length) ++statistics.len_errors;
    if (!options.perf && bytes.size()==length) {
        std::array<std::uint8_t,payload_max> expected_bytes{};
        (void)test::pattern_fill(expected_bytes,options.seed,expected,options.config.max_payload,options.varlen);
        const bool different=options.latency
            ? std::memcmp(bytes.data(),expected_bytes.data(),8)!=0
                || std::memcmp(bytes.data()+16,expected_bytes.data()+16,length-16U)!=0
            : std::memcmp(bytes.data(),expected_bytes.data(),length)!=0;
        if (different) ++statistics.corrupt;
    }
    return statistics.gaps || statistics.dups || statistics.corrupt || statistics.len_errors
        ? Status::protocol_error:Status::ok;
}

Status consume(Consumer& port,const Options& options,Statistics& statistics) noexcept
{
    std::array<std::uint8_t,payload_max> private_buffer{};
    std::uint64_t last_control=0;
    for (;;) {
        const auto now=now_ns();
        if (now==0) return Status::system_error;
        if (now-last_control>=control_slice) {
            const auto status=check_state(port);
            if (status!=Status::ok) return status;
            last_control=now;
        }
        RecvLease lease;
        std::span<const std::uint8_t> payload;
        std::uint32_t length=0;
        std::uint64_t observed=0;
        Status status;
        if (!options.lease && options.batch==1 && !options.latency) {
            for (;;) {
                const auto started=now_ns();
                if (started==0) return Status::system_error;
                status=port.recv_until(private_buffer,length,deadline_after(started,options.op_timeout_ns));
                if (status!=Status::timeout) break;
                timeout_observed(statistics,started);
            }
            if (status==Status::ok) payload=std::span<const std::uint8_t>{private_buffer}.first(length);
        } else {
            for (;;) {
                status=port.peek(lease);
                if (status!=Status::would_block) break;
                status=await_queue(port,options,statistics);
                if (status!=Status::ok) return status;
            }
            if (status==Status::ok) {
                payload=lease.bytes();
                length=static_cast<std::uint32_t>(payload.size());
                if (options.latency) {
                    observed=now_ns();
                    if (observed==0) {lease.unpeek();return Status::system_error;}
                }
                if (!options.lease || !options.perf) {
                    // 解析只使用私有副本；長度沿用成功 peek 取得的已驗證值。
                    std::memcpy(private_buffer.data(),payload.data(),length);
                    payload=std::span<const std::uint8_t>{private_buffer}.first(length);
                }
            }
        }
        if (status!=Status::ok) return status;
        const bool after_wait=port.take_wait_wake();
        std::uint64_t sequence=0;
        status=verify(options,statistics,payload,sequence);
        bool sample=false;
        if (status==Status::ok) status=measure(port,statistics,length,sample);
        if (status!=Status::ok) {lease.unpeek();return status;}
        if (options.latency && sample) {
            const auto timestamp=test::get_le64(payload.subspan(8,8));
            const auto latency=observed>=timestamp?observed-timestamp:0;
            if (observed<timestamp) ++statistics.ts_negative;
            const auto bucket=test::histogram_index(latency);
            ++statistics.latency[bucket];
            if (after_wait) ++statistics.after_wait[bucket];
        }
        counted(statistics,sequence,length);
        if (lease) {
            status=lease.defer();
            if (status==Status::ok && port.deferred_count()>=options.batch) status=port.flush_release();
            if (status!=Status::ok) return status;
        }
        if (options.consumer_delay_us!=0 && statistics.count%options.consumer_delay_every==0) {
            status=pause_for(port,options.consumer_delay_us*1000ULL);
            if (status!=Status::ok) return status;
        }
    }
}

void histogram(std::FILE* file,const std::array<std::uint64_t,496>& values) noexcept
{
    std::fputc('[',file);
    bool first=true;
    for (std::size_t i=0;i<values.size();++i) {
        if (values[i]!=0) {
            std::fprintf(file,"%s[%zu,%" PRIu64 "]",first?"":",",i,values[i]);
            first=false;
        }
    }
    std::fputc(']',file);
}

template<class Port> Status save_statistics(const Options& options,Port& port,Statistics& statistics,
                                            Status status) noexcept
{
    try {
        const char* role=options.role==ProcessRole::producer?"producer":"consumer";
        const auto path=options.out_dir+"/"+role+".s"+std::to_string(options.session_index)+".json";
        auto* file=std::fopen(path.c_str(),"we");
        if (!file) return Status::system_error;
        if (statistics.measure_start!=0 && statistics.measure_end==0) statistics.measure_end=now_ns();
        const auto waiting=port.wait_stats();
        std::fprintf(file,"{\"engine\":\"cpp\",\"role\":\"%s\",\"status\":",role);
        json_string(file,status_name(status));
        std::fprintf(file,
            ",\"count\":%" PRIu64 ",\"bytes\":%" PRIu64 ",\"first_seq\":%" PRIu64 ",\"last_seq\":%" PRIu64
            ",\"would_block\":%" PRIu64 ",\"spins\":%" PRIu64 ",\"spin_limit_final\":%" PRIu32
            ",\"flushes\":%" PRIu64 ",\"futex_waits\":%" PRIu64 ",\"futex_wakes\":%" PRIu64
            ",\"futex_eagain\":%" PRIu64 ",\"futex_eintr\":%" PRIu64 ",\"slice_timeouts\":%" PRIu64
            ",\"late_ready\":%" PRIu64 ",\"sys_calls\":%" PRIu64 ",\"op_timeouts\":%" PRIu64
            ",\"first_timeout_elapsed_ms\":%.6f,\"rate_lag\":%" PRIu64
            ",\"verify\":{\"gaps\":%" PRIu64 ",\"dups\":%" PRIu64 ",\"corrupt\":%" PRIu64 ",\"len_errors\":%" PRIu64 "}"
            ",\"measure\":{\"count\":%" PRIu64 ",\"bytes\":%" PRIu64 ",\"t_start_ns\":%" PRIu64 ",\"t_end_ns\":%" PRIu64 "}"
            ",\"latency_hist\":",
            statistics.count,statistics.bytes,statistics.first_seq,statistics.last_seq,port.would_block(),
            waiting.spins,waiting.spin_limit_final,waiting.flushes,waiting.futex_waits,waiting.futex_wakes,
            waiting.futex_eagain,waiting.futex_eintr,waiting.slice_timeouts,waiting.late_ready,sys::count(),
            waiting.op_timeouts,static_cast<double>(statistics.first_timeout_ns)/1000000.0,statistics.rate_lag,
            statistics.gaps,statistics.dups,statistics.corrupt,statistics.len_errors,
            statistics.measure_count,statistics.measure_bytes,statistics.measure_start,statistics.measure_end);
        histogram(file,statistics.latency);
        std::fputs(",\"latency_hist_after_wait\":",file);
        histogram(file,statistics.after_wait);
        std::fprintf(file,",\"ts_negative\":%" PRIu64 "}\n",statistics.ts_negative);
        const bool failed=std::ferror(file)!=0;
        const int closed=std::fclose(file);
        return failed || closed!=0?Status::system_error:Status::ok;
    } catch (...) {
        return Status::system_error;
    }
}

template<class Port> int run_role(const Options& options,Port& port,UniqueFd& memory) noexcept
{
    Statistics statistics;
    auto status=Status::system_error;
    bool data_started=false,normal=false;
    auto wait=options.wait;
    wait.control_fd=3;
    wait.pre_wait_sleep_ms=options.session_index==0
        ? (options.role==ProcessRole::producer?options.producer_pre_wait_ms:options.consumer_pre_wait_ms):0;
    if (options.session_index!=0) wait.chaos_enabled=false;
    status=Port::open_fd(memory.get(),options.generation,wait,port);
    if (status==Status::ok && !same_config(port.config(),options.config)) status=Status::abi_mismatch;
    if (status==Status::ok) {
        const auto fd=memory.release();
        if (sys::close(fd)!=0) status=Status::system_error;
    }
    if (status==Status::ok) {
        configure_injection(port,options);
        if (!send_frame(3,attached,0,0)) status=Status::peer_lost;
    }
    if (status==Status::ok) status=await_start(port);
    if (status==Status::ok) {
        data_started=true;
        const auto delay=options.session_index==0
            ? (options.role==ProcessRole::producer?options.producer_start_delay_ms:options.consumer_start_delay_ms):0;
        if (delay!=0) status=pause_for(port,delay*1000000ULL);
        if (status==Status::ok) {
            if constexpr (std::is_same_v<Port,Producer>) status=produce(port,options,statistics);
            else status=consume(port,options,statistics);
        }
        if constexpr (std::is_same_v<Port,Producer>) normal=status==Status::ok || status==Status::shutting_down;
        else normal=status==Status::end_of_stream;
        if (normal) {
            if constexpr (std::is_same_v<Port,Producer>) status=port.flush();
            else status=port.flush_release();
            normal=status==Status::ok;
        }
    }
    if (normal) {
        status=save_statistics(options,port,statistics,Status::ok);
        if (status==Status::ok && send_frame(3,options.role==ProcessRole::producer?producer_done:consumer_done,
                                            0,statistics.count)) return 0;
        status=Status::system_error;
    }
    (void)save_statistics(options,port,statistics,status);
    if (status==Status::session_aborted || status==Status::peer_lost) return 2;
    (void)send_frame(3,fatal,static_cast<std::uint32_t>(status),statistics.count);
    std::fprintf(stderr,"ERROR worker %s: %s%s\n",
                 options.role==ProcessRole::producer?"producer":"consumer",status_name(status),
                 data_started?"":" during startup");
    return status==Status::protocol_error && data_started?3:4;
}
} // namespace

int worker(const Options& options)
{
    sys::set_crash(options.session_index==0 && options.syscall_crash_enabled
        && options.syscall_crash_role==options.role?options.syscall_crash_n:0);
    UniqueFd control{3},memory{4};
    int type=0;
    if (sys::prctl_pdeathsig(SIGKILL)!=0 || sys::getppid()!=options.parent_pid || !signals()
        || sys::socket_type(control.get(),&type)!=0 || type!=SOCK_SEQPACKET) {
        (void)send_frame(control.get(),fatal,static_cast<std::uint32_t>(Status::system_error),0);
        std::fprintf(stderr,"ERROR worker: invalid inherited process resources\n");
        return 4;
    }
    const int cpu=options.role==ProcessRole::producer?options.cpu_producer:options.cpu_consumer;
    if (cpu>=0) {
        cpu_set_t cpus;
        CPU_ZERO(&cpus);
        if (cpu>=CPU_SETSIZE) return 4;
        CPU_SET(static_cast<std::size_t>(cpu),&cpus);
        if (sys::sched_setaffinity(0,sizeof(cpus),&cpus)!=0) {
            (void)send_frame(control.get(),fatal,static_cast<std::uint32_t>(Status::system_error),0);
            return 4;
        }
    }
    if (options.role==ProcessRole::producer) {
        Producer producer;
        return run_role(options,producer,memory);
    }
    if (options.role==ProcessRole::consumer) {
        Consumer consumer;
        return run_role(options,consumer,memory);
    }
    (void)send_frame(control.get(),fatal,static_cast<std::uint32_t>(Status::invalid_argument),0);
    return 4;
}
} // namespace ipc::runtime
