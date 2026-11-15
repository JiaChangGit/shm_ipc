#pragma once
#include "internal.hpp"
#include <cstdio>
#include <span>
#include <string>
#include <string_view>
#include <sys/types.h>

namespace ipc::runtime {
enum class ProcessRole : std::uint32_t { controller=0,producer=1,consumer=2 };
struct Options {
    Config config;
    WaitOptions wait;
    std::string out_dir;
    std::string producer_exe="/proc/self/exe",consumer_exe="/proc/self/exe";
    bool lease=false,perf=false,varlen=false,latency=false,duration_mode=false;
    std::uint64_t messages=0,duration_ns=0,warmup_ns=0,seed=1;
    std::uint32_t batch=1,sessions=1,initial_epoch=0;
    std::uint64_t rate=0,burst=0,burst_gap_us=0;
    std::uint64_t producer_delay_us=0,producer_delay_every=1;
    std::uint64_t consumer_delay_us=0,consumer_delay_every=1;
    std::uint64_t op_timeout_ns=10000000000ULL,watchdog_ns=0;
    int cpu_producer=-1,cpu_consumer=-1;
    std::uint32_t producer_pre_wait_ms=0,consumer_pre_wait_ms=0;
    std::uint64_t producer_start_delay_ms=0,consumer_start_delay_ms=0;
    bool crash_enabled=false;
    ProcessRole crash_role=ProcessRole::controller;
    std::string crash_point;
    std::uint64_t crash_n=0;
    bool syscall_crash_enabled=false;
    ProcessRole syscall_crash_role=ProcessRole::controller;
    std::uint64_t syscall_crash_n=0;
    ProcessRole role=ProcessRole::controller;
    Generation generation{};
    pid_t parent_pid=0;
    std::uint32_t session_index=0;
    std::span<char*> original_argv;
};
inline constexpr std::uint32_t attached=1,start=2,producer_done=3,consumer_done=4,fatal=5;
struct Frame { std::uint32_t type=0,code=0; std::uint64_t arg=0; };
[[nodiscard]] bool send_frame(int,std::uint32_t,std::uint32_t,std::uint64_t) noexcept;
// 完整 frame=1，EOF=0，錯誤=-1；格式錯誤設 errno=EPROTO。
[[nodiscard]] int recv_frame(int,Frame&,int flags=0) noexcept;
[[nodiscard]] std::uint64_t now_ns() noexcept;
[[nodiscard]] bool sleep_ns(std::uint64_t) noexcept;
void json_string(std::FILE*,std::string_view) noexcept;
[[nodiscard]] const char* status_name(Status) noexcept;
[[nodiscard]] int cli(int,char**,bool worker_mode);
[[nodiscard]] int controller(const Options&);
[[nodiscard]] int worker(const Options&);
} // namespace ipc::runtime
