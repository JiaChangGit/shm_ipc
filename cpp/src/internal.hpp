#pragma once
#include "ipc.hpp"
#include "layout.hpp"

namespace ipc::detail {
enum class HookPoint { before_slot_write,before_tail_publish,after_tail_publish,after_wake,
                       before_wait,before_slot_read,before_head_release,after_head_release,pre_wait };
struct SpinState { std::uint32_t limit=256; std::uint64_t waits=0; };
[[nodiscard]] std::uint32_t spin_limit(SpinState&) noexcept;
void spin_feedback(SpinState&,bool satisfied,std::uint32_t spins) noexcept;
struct Endpoint {
    Region region;
    Role role=Role::producer;
    WaitOptions options;
    std::uint64_t tail_local=0,head_local=0;
    std::uint32_t staged=0,deferred=0;
    bool claimed=false,peeked=false;
    std::uint64_t *head=nullptr,*tail=nullptr;
    std::uint32_t *state=nullptr,*ne_epoch=nullptr,*nf_epoch=nullptr;
    std::uint32_t *ne_waiters=nullptr,*nf_waiters=nullptr;
    WaitStats stats;
    std::uint64_t would_blocks=0;
    SpinState spin;
    std::uint64_t chaos_state=0;
    bool pre_wait_sleep_done=false;
    bool crash_enabled=false;
    HookPoint crash_point=HookPoint::before_slot_write;
    std::uint64_t crash_n=0,crash_wait_count=0;
};
struct RuntimeAccess {
    static void set_crash(Producer&,HookPoint,std::uint64_t) noexcept;
    static void set_crash(Consumer&,HookPoint,std::uint64_t) noexcept;
    [[nodiscard]] static std::uint32_t state(const Producer&) noexcept;
    [[nodiscard]] static std::uint32_t state(const Consumer&) noexcept;
};
void initialize_wait(Endpoint&) noexcept;
void hook(Endpoint&,HookPoint) noexcept;
[[nodiscard]] Status notify_not_empty(Endpoint&) noexcept;
[[nodiscard]] Status notify_not_full(Endpoint&) noexcept;
[[nodiscard]] Status send_claim(Endpoint&,std::uint8_t*&) noexcept;
[[nodiscard]] Status send_stage(Endpoint&,std::uint32_t) noexcept;
[[nodiscard]] Status send_flush(Endpoint&) noexcept;
void send_cancel(Endpoint&) noexcept;
[[nodiscard]] Status recv_peek(Endpoint&,const std::uint8_t*&,std::uint32_t&) noexcept;
[[nodiscard]] Status recv_defer(Endpoint&) noexcept;
[[nodiscard]] Status recv_flush(Endpoint&) noexcept;
void recv_unpeek(Endpoint&) noexcept;
[[nodiscard]] Status wait_for(Endpoint&,bool readable,std::uint64_t deadline_ns) noexcept;
} // namespace ipc::detail
