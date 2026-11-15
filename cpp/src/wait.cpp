#include "internal.hpp"
#include "system.hpp"

#include <algorithm>
#include <cerrno>
#include <limits>

namespace ipc::detail {
namespace {
constexpr std::uint64_t ns_per_ms=1000000ULL;
constexpr std::uint64_t control_interval=50ULL*ns_per_ms;

std::uint64_t mix(std::uint64_t value) noexcept
{
    value+=0x9e3779b97f4a7c15ULL;
    value=(value^(value>>30U))*0xbf58476d1ce4e5b9ULL;
    value=(value^(value>>27U))*0x94d049bb133111ebULL;
    return value^(value>>31U);
}

bool clock_now(std::uint64_t& result) noexcept
{
    timespec time{};
    if (sys::clock_gettime(CLOCK_MONOTONIC,&time)!=0) return false;
    result=static_cast<std::uint64_t>(time.tv_sec)*1000000000ULL
        +static_cast<std::uint64_t>(time.tv_nsec);
    return true;
}

void sleep_ns(std::uint64_t duration) noexcept
{
    const timespec time{static_cast<time_t>(duration/1000000000ULL),
                        static_cast<long>(duration%1000000000ULL)};
    (void)sys::clock_nanosleep(CLOCK_MONOTONIC,0,&time,nullptr);
}

Status control_status(const Endpoint& endpoint) noexcept
{
    if (endpoint.options.control_fd<0) return Status::ok;
    pollfd descriptor{endpoint.options.control_fd,POLLIN|POLLRDHUP,0};
    if (sys::poll(&descriptor,1,0)<0 || (descriptor.revents&POLLNVAL)!=0)
        return Status::system_error;
    if ((descriptor.revents&(POLLHUP|POLLRDHUP|POLLERR))!=0) return Status::peer_lost;
    // 可讀不等於 EOF；不偷讀控制 frame，也不把零長 record 當斷線。
    return Status::ok;
}

bool ready(Endpoint& endpoint,bool readable) noexcept
{
    const auto state=atomic(*endpoint.state).load(std::memory_order_acquire);
    if (readable) {
        if (state!=static_cast<std::uint32_t>(State::running)
            && state!=static_cast<std::uint32_t>(State::stopping)
            && state!=static_cast<std::uint32_t>(State::draining)) return true;
    } else if (state!=static_cast<std::uint32_t>(State::running)) return true;

    auto* const peer=readable?endpoint.tail:endpoint.head;
    const auto value=endpoint.region.config().notify==Notify::cond
        ? atomic(*peer).load(std::memory_order_seq_cst)
        : atomic(*peer).load(std::memory_order_acquire);
    const auto capacity=endpoint.region.config().capacity;
    if (readable) {
        const auto available=value-(endpoint.head_local+endpoint.deferred);
        return endpoint.deferred>capacity || available>capacity-endpoint.deferred
            || available!=0 || state==static_cast<std::uint32_t>(State::draining);
    }
    const auto used=endpoint.tail_local+endpoint.staged-value;
    return used>capacity || used<endpoint.staged || used<capacity;
}

class WaitRegistration {
    std::uint32_t* word_;
public:
    explicit WaitRegistration(std::uint32_t* word) noexcept : word_(word)
    {
        if (word_) atomic(*word_).store(1,std::memory_order_seq_cst);
    }
    ~WaitRegistration()
    {
        if (word_) atomic(*word_).store(0,std::memory_order_release);
    }
    WaitRegistration(const WaitRegistration&)=delete;
    WaitRegistration& operator=(const WaitRegistration&)=delete;
};

Status notify(Endpoint& endpoint,std::uint32_t* epoch,std::uint32_t* waiters) noexcept
{
    ++endpoint.stats.flushes;
    const auto mode=endpoint.region.config().notify;
    if (mode==Notify::poll) return Status::ok;
    if (mode==Notify::cond && atomic(*waiters).load(std::memory_order_seq_cst)==0)
        return Status::ok;
    (void)atomic(*epoch).fetch_add(1,std::memory_order_release);
    ++endpoint.stats.futex_wakes;
    const int result=sys::futex_wake(epoch,1);
    hook(endpoint,HookPoint::after_wake);
    return result<0?Status::system_error:Status::ok;
}
} // namespace

std::uint32_t spin_limit(SpinState& spin) noexcept
{
    ++spin.waits;
    return spin.waits%32U==0?16384U:spin.limit;
}

void spin_feedback(SpinState& spin,bool satisfied,std::uint32_t spins) noexcept
{
    const std::uint64_t next=satisfied
        ? (3ULL*spin.limit+2ULL*spins+16ULL)/4ULL
        : static_cast<std::uint64_t>(spin.limit/2U);
    spin.limit=static_cast<std::uint32_t>(std::clamp(next,std::uint64_t{16},std::uint64_t{16384}));
}

void initialize_wait(Endpoint& endpoint) noexcept
{
    endpoint.spin=SpinState{};
    endpoint.chaos_state=mix(endpoint.options.chaos_seed^static_cast<std::uint64_t>(endpoint.role));
    endpoint.pre_wait_sleep_done=false;
    if (endpoint.options.wait_slice_ms==0) endpoint.options.wait_slice_ms=50;
    endpoint.stats.spin_limit_final=endpoint.region.config().notify==Notify::poll?0:
        (endpoint.options.spin_auto?endpoint.spin.limit:endpoint.options.spin_limit);
}

void hook(Endpoint& endpoint,HookPoint point) noexcept
{
    if(endpoint.crash_enabled && point==endpoint.crash_point) {
        std::uint64_t count=0;
        if(point==HookPoint::before_wait) count=++endpoint.crash_wait_count;
        else if(endpoint.role==Role::producer) {
            count=endpoint.tail_local+endpoint.staged-endpoint.region.config().initial_position;
            if(point==HookPoint::before_slot_write) ++count;
        } else {
            count=endpoint.head_local+endpoint.deferred-endpoint.region.config().initial_position;
            if(point==HookPoint::before_slot_read) ++count;
        }
        if(count>=endpoint.crash_n) {
            (void)sys::kill(sys::getpid(),SIGKILL);
            sys::exit(4);
        }
    }
    if (point==HookPoint::pre_wait && !endpoint.pre_wait_sleep_done
        && endpoint.options.pre_wait_sleep_ms!=0) {
        endpoint.pre_wait_sleep_done=true;
        sleep_ns(static_cast<std::uint64_t>(endpoint.options.pre_wait_sleep_ms)*ns_per_ms);
    }
    if (endpoint.options.chaos_enabled) {
        endpoint.chaos_state=mix(endpoint.chaos_state);
        if ((endpoint.chaos_state&63U)==0)
            sleep_ns(((endpoint.chaos_state>>8U)%2000U)*1000ULL);
    }
}

Status notify_not_empty(Endpoint& endpoint) noexcept
{ return notify(endpoint,endpoint.ne_epoch,endpoint.ne_waiters); }
Status notify_not_full(Endpoint& endpoint) noexcept
{ return notify(endpoint,endpoint.nf_epoch,endpoint.nf_waiters); }

Status wait_for(Endpoint& endpoint,bool readable,std::uint64_t deadline_ns) noexcept
{
    const auto flushed=readable?recv_flush(endpoint):send_flush(endpoint);
    if (flushed!=Status::ok) return flushed;
    const auto mode=endpoint.region.config().notify;
    const bool adaptive=mode!=Notify::poll && endpoint.options.spin_auto;
    const std::uint32_t limit=mode==Notify::poll?0:
        (adaptive?spin_limit(endpoint.spin):endpoint.options.spin_limit);
    std::uint64_t spins=0,last_control=0;
    auto* const epoch=readable?endpoint.ne_epoch:endpoint.nf_epoch;
    auto* const waiters=readable?endpoint.ne_waiters:endpoint.nf_waiters;
    for (;;) {
        if (ready(endpoint,readable)) {
            if (adaptive) {
                spin_feedback(endpoint.spin,true,static_cast<std::uint32_t>(spins));
                endpoint.stats.spin_limit_final=endpoint.spin.limit;
            }
            return Status::ok;
        }
        if ((spins&1023U)==0) {
            std::uint64_t now=0;
            if (!clock_now(now)) return Status::system_error;
            if (now>=deadline_ns) { ++endpoint.stats.op_timeouts; return Status::timeout; }
            if (endpoint.options.control_fd>=0 && (last_control==0 || now-last_control>=control_interval)) {
                const auto status=control_status(endpoint);
                if (status!=Status::ok) return status;
                last_control=now;
            }
        }
        if (mode==Notify::poll || spins<limit) {
            __builtin_ia32_pause();
            ++spins;
            ++endpoint.stats.spins;
            continue;
        }
        if (adaptive) {
            spin_feedback(endpoint.spin,false,static_cast<std::uint32_t>(spins));
            endpoint.stats.spin_limit_final=endpoint.spin.limit;
        }
        int result=0,error=0;
        {
            WaitRegistration registration{mode==Notify::cond?waiters:nullptr};
            // epoch 必須在重新檢查 predicate 前讀；hook 不能移到重新檢查之前。
            const auto observed=atomic(*epoch).load(std::memory_order_acquire);
            if (ready(endpoint,readable)) return Status::ok;
            hook(endpoint,HookPoint::pre_wait);
            hook(endpoint,HookPoint::before_wait);
            std::uint64_t now=0;
            if (!clock_now(now)) return Status::system_error;
            if (now>=deadline_ns) { ++endpoint.stats.op_timeouts; return Status::timeout; }
            if (endpoint.options.control_fd>=0 && (last_control==0 || now-last_control>=control_interval)) {
                const auto status=control_status(endpoint);
                if (status!=Status::ok) return status;
                last_control=now;
            }
            std::uint64_t slice=static_cast<std::uint64_t>(endpoint.options.wait_slice_ms)*ns_per_ms;
            if (endpoint.options.control_fd>=0) slice=std::min(slice,control_interval);
            slice=std::min(slice,deadline_ns-now);
            const timespec timeout{static_cast<time_t>(slice/1000000000ULL),
                                   static_cast<long>(slice%1000000000ULL)};
            ++endpoint.stats.futex_waits;
            result=sys::futex_wait(epoch,observed,&timeout);
            error=errno;
            endpoint.stats.woke_from_futex=true;
        }
        if (result<0) {
            if (error==EAGAIN) ++endpoint.stats.futex_eagain;
            else if (error==EINTR) ++endpoint.stats.futex_eintr;
            else if (error==ETIMEDOUT) {
                ++endpoint.stats.slice_timeouts;
                if (ready(endpoint,readable)) ++endpoint.stats.late_ready;
            } else return Status::system_error;
        }
        spins=0;
    }
}
} // namespace ipc::detail

namespace ipc {
Status Producer::wait_writable(std::uint64_t deadline_ns) noexcept
{ return endpoint_?detail::wait_for(*endpoint_,false,deadline_ns):Status::invalid_state; }
Status Consumer::wait_readable(std::uint64_t deadline_ns) noexcept
{ return endpoint_?detail::wait_for(*endpoint_,true,deadline_ns):Status::invalid_state; }
Status Producer::send_until(std::span<const std::uint8_t> bytes,std::uint64_t deadline_ns) noexcept
{
    for (;;) {
        const auto status=try_send(bytes);
        if (status!=Status::would_block) return status;
        const auto waited=wait_writable(deadline_ns);
        if (waited!=Status::ok) return waited;
    }
}
Status Consumer::recv_until(std::span<std::uint8_t> bytes,std::uint32_t& length,std::uint64_t deadline_ns) noexcept
{
    for (;;) {
        const auto status=try_recv(bytes,length);
        if (status!=Status::would_block) return status;
        const auto waited=wait_readable(deadline_ns);
        if (waited!=Status::ok) return waited;
    }
}
} // namespace ipc
