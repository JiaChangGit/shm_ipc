#include "runtime.hpp"
#include "system.hpp"
#include <array>
#include <cerrno>
#include <charconv>
#include <cmath>
#include <cstdlib>
#include <iostream>
#include <limits>
#include <utility>

namespace ipc::runtime {
namespace {
constexpr auto signed_bound=static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max());
bool number(std::string_view text,std::uint64_t& value) noexcept
{
    if(text.empty() || text.front()<'0' || text.front()>'9') return false;
    int base=10;
    if(text.size()>2 && text[0]=='0' && (text[1]=='x' || text[1]=='X')) {base=16;text.remove_prefix(2);}
    else if(text.size()>1 && text[0]=='0') {base=8;text.remove_prefix(1);}
    const auto result=std::from_chars(text.data(),text.data()+text.size(),value,base);
    return result.ec==std::errc{} && result.ptr==text.data()+text.size();
}
bool seconds(const char* text,std::uint64_t& value) noexcept
{
    if(!text || text[0]<'0' || text[0]>'9') return false;
    errno=0;
    char* end=nullptr;
    const double v=std::strtod(text,&end);
    if(errno || end==text || *end || !std::isfinite(v) || v<0 || v>=static_cast<double>(signed_bound)/1e9)
        return false;
    value=static_cast<std::uint64_t>(v*1e9);
    return true;
}
bool role(std::string_view name,ProcessRole& result) noexcept
{
    if(name=="producer") result=ProcessRole::producer;
    else if(name=="consumer") result=ProcessRole::consumer;
    else if(name=="controller") result=ProcessRole::controller;
    else return false;
    return true;
}
bool injection(Options& o,std::string_view text,bool syscall_mode)
{
    const auto colon=text.find(':');
    if(colon==std::string_view::npos) return false;
    ProcessRole selected{};
    if(!role(text.substr(0,colon),selected)) return false;
    text.remove_prefix(colon+1);
    std::uint64_t n=0;
    if(syscall_mode) {
        if(!number(text,n) || n==0) return false;
        o.syscall_crash_enabled=true;o.syscall_crash_role=selected;o.syscall_crash_n=n;
        return true;
    }
    const auto next=text.find(':');
    if(next==std::string_view::npos || !number(text.substr(next+1),n)
       || (selected!=ProcessRole::controller && n==0)
       || (selected==ProcessRole::controller && n>signed_bound/1000000ULL)) return false;
    const auto point=text.substr(0,next);
    constexpr std::array<std::string_view,5> producer{"BEFORE_SLOT_WRITE","BEFORE_TAIL_PUBLISH",
        "AFTER_TAIL_PUBLISH","AFTER_WAKE","BEFORE_WAIT"};
    constexpr std::array<std::string_view,5> consumer{"BEFORE_SLOT_READ","BEFORE_HEAD_RELEASE",
        "AFTER_HEAD_RELEASE","AFTER_WAKE","BEFORE_WAIT"};
    constexpr std::array<std::string_view,5> controller_points{"AFTER_CREATE","AFTER_SPAWN",
        "AFTER_ATTACHED","RUNNING","DRAINING"};
    const auto& choices=selected==ProcessRole::producer?producer:
        (selected==ProcessRole::consumer?consumer:controller_points);
    bool found=false;
    for(auto candidate:choices) if(candidate==point) found=true;
    if(!found) return false;
    o.crash_enabled=true;o.crash_role=selected;o.crash_point=point;o.crash_n=n;
    return true;
}
bool hook_option(Options& o,std::string_view text) noexcept
{
    const auto equal=text.find('=');
    if(equal==std::string_view::npos) return false;
    std::uint64_t value=0;
    if(!number(text.substr(equal+1),value)) return false;
    const auto key=text.substr(0,equal);
    if(key=="producer_pre_wait_sleep_ms" || key=="consumer_pre_wait_sleep_ms") {
        if(value>std::numeric_limits<std::uint32_t>::max()) return false;
        (key=="producer_pre_wait_sleep_ms"?o.producer_pre_wait_ms:o.consumer_pre_wait_ms)=static_cast<std::uint32_t>(value);
    } else if(key=="producer_start_delay_ms" || key=="consumer_start_delay_ms") {
        if(value>signed_bound/1000000ULL) return false;
        (key=="producer_start_delay_ms"?o.producer_start_delay_ms:o.consumer_start_delay_ms)=value;
    } else return false;
    return true;
}
}

int cli(int argc,char** argv,bool worker_mode)
{
    Options o;
    o.original_argv={argv,static_cast<std::size_t>(argc)};
    bool messages=false,duration=false,warmup=false;
    unsigned prefix=0;
    const auto invalid=[&]() {
        std::cerr<<"ERROR: invalid "<<(worker_mode?"worker":"run")<<" arguments\n";
        return 1;
    };
    for(int i=2;i<argc;++i) {
        const std::string_view key=argv[i];
        if(key=="--varlen") {o.varlen=true;continue;}
        if(key=="--latency") {o.latency=true;continue;}
        if(++i>=argc) return invalid();
        const std::string_view value=argv[i];
        if(key=="--out-dir") {o.out_dir=value;continue;}
        if(key=="--producer-exe") {o.producer_exe=value;continue;}
        if(key=="--consumer-exe") {o.consumer_exe=value;continue;}
        if(key=="--notify") {
            if(value=="poll") o.config.notify=Notify::poll;
            else if(value=="always") o.config.notify=Notify::always;
            else if(value=="cond") o.config.notify=Notify::cond;
            else return invalid();
            continue;
        }
        if(key=="--api") {
            if(value=="copy") o.lease=false;
            else if(value=="lease") o.lease=true;
            else return invalid();
            continue;
        }
        if(key=="--profile") {
            if(value=="correctness") o.perf=false;
            else if(value=="perf") o.perf=true;
            else return invalid();
            continue;
        }
        if(key=="--spin") {
            o.wait.spin_auto=value=="auto";
            std::uint64_t n=0;
            if(!o.wait.spin_auto) {
                if(!number(value,n) || n>std::numeric_limits<std::uint32_t>::max()) return invalid();
                o.wait.spin_limit=static_cast<std::uint32_t>(n);
            }
            continue;
        }
        if(key=="--duration-s" || key=="--warmup-s" || key=="--watchdog-s") {
            std::uint64_t n=0;
            if(!seconds(argv[i],n)) return invalid();
            if(key=="--duration-s") {
                if(duration || !n) return invalid();
                duration=true;o.duration_mode=true;o.duration_ns=n;
            } else if(key=="--warmup-s") {warmup=true;o.warmup_ns=n;}
            else o.watchdog_ns=n;
            continue;
        }
        if(key=="--hook") {if(!hook_option(o,value)) return invalid();continue;}
        if(key=="--crash-at" || key=="--crash-at-syscall") {
            if(!injection(o,value,key=="--crash-at-syscall")) return invalid();
            continue;
        }
        if(worker_mode && key=="--role") {
            if((prefix&1U) || !role(value,o.role) || o.role==ProcessRole::controller) return invalid();
            prefix|=1U;continue;
        }
        if(worker_mode && key=="--generation") {
            if((prefix&2U) || value.size()!=32) return invalid();
            for(std::size_t k=0;k<16;++k) {
                unsigned byte=0;
                const auto r=std::from_chars(value.data()+2*k,value.data()+2*k+2,byte,16);
                if(r.ec!=std::errc{} || r.ptr!=value.data()+2*k+2) return invalid();
                o.generation[k]=static_cast<std::uint8_t>(byte);
            }
            prefix|=2U;continue;
        }
        std::uint64_t n=0;
        if(!number(value,n)) return invalid();
        std::uint32_t* small=nullptr;
        std::uint64_t minimum=0,maximum=std::numeric_limits<std::uint32_t>::max();
        if(key=="--capacity") {small=&o.config.capacity;minimum=2;maximum=65536;}
        else if(key=="--max-payload") {small=&o.config.max_payload;minimum=payload_min;maximum=payload_max;}
        else if(key=="--wait-slice-ms") {small=&o.wait.wait_slice_ms;minimum=1;}
        else if(key=="--batch") {small=&o.batch;minimum=1;}
        else if(key=="--sessions") {small=&o.sessions;minimum=1;}
        else if(key=="--initial-epoch") small=&o.initial_epoch;
        if(small) {
            if(n<minimum || n>maximum) return invalid();
            *small=static_cast<std::uint32_t>(n);continue;
        }
        if(key=="--messages") {
            if(messages || !n) return invalid();
            messages=true;o.messages=n;continue;
        }
        if(key=="--op-timeout-ms") {
            if(!n || n>signed_bound/1000000ULL) return invalid();
            o.op_timeout_ns=n*1000000ULL;continue;
        }
        if(key=="--cpu-producer" || key=="--cpu-consumer") {
            if(n>=CPU_SETSIZE) return invalid();
            (key=="--cpu-producer"?o.cpu_producer:o.cpu_consumer)=static_cast<int>(n);continue;
        }
        if(key=="--chaos") {o.wait.chaos_enabled=true;o.wait.chaos_seed=n;continue;}
        if(worker_mode && key=="--parent-pid") {
            if((prefix&4U) || !n || n>static_cast<std::uint64_t>(std::numeric_limits<pid_t>::max())) return invalid();
            prefix|=4U;o.parent_pid=static_cast<pid_t>(n);continue;
        }
        if(worker_mode && key=="--session-index") {
            if((prefix&8U) || n>std::numeric_limits<std::uint32_t>::max()) return invalid();
            prefix|=8U;o.session_index=static_cast<std::uint32_t>(n);continue;
        }
        const std::array<std::pair<std::string_view,std::uint64_t*>,9> wide{{
            {"--initial-position",&o.config.initial_position},{"--seed",&o.seed},{"--rate",&o.rate},
            {"--burst",&o.burst},{"--burst-gap-us",&o.burst_gap_us},
            {"--producer-delay-us",&o.producer_delay_us},{"--producer-delay-every",&o.producer_delay_every},
            {"--consumer-delay-us",&o.consumer_delay_us},{"--consumer-delay-every",&o.consumer_delay_every}}};
        bool recognized=false;
        for(auto [name,field]:wide) if(key==name) {*field=n;recognized=true;break;}
        if(!recognized) return invalid();
    }
    std::uint32_t stride=0;
    std::size_t size=0;
    if(o.out_dir.empty() || o.producer_exe.empty() || o.consumer_exe.empty()
       || messages==duration || (warmup && !duration) || (worker_mode && prefix!=15U)
       || layout_size(o.config,stride,size)!=Status::ok
       || o.messages>std::numeric_limits<std::uint64_t>::max()-o.config.initial_position
       || o.config.initial_position==std::numeric_limits<std::uint64_t>::max()
       || o.duration_ns>signed_bound-o.warmup_ns || o.producer_delay_every==0 || o.consumer_delay_every==0
       || o.burst_gap_us>signed_bound/1000ULL || o.producer_delay_us>signed_bound/1000ULL
       || o.consumer_delay_us>signed_bound/1000ULL || (o.burst_gap_us && !o.burst)) return invalid();
    if(worker_mode && o.session_index>0) {
        o.crash_enabled=false;o.syscall_crash_enabled=false;o.wait.chaos_enabled=false;
        o.producer_pre_wait_ms=0;o.consumer_pre_wait_ms=0;
        o.producer_start_delay_ms=0;o.consumer_start_delay_ms=0;
    }
    return worker_mode?worker(o):controller(o);
}
} // namespace ipc::runtime
