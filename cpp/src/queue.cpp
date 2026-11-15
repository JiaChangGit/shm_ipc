#include "internal.hpp"

#include <atomic>
#include <cstring>
#include <new>
#include <utility>

namespace ipc::detail {
namespace {
SlotHeader* slot_at(Endpoint& ep,std::uint64_t position) noexcept
{
    const std::uint64_t index=position & (static_cast<std::uint64_t>(ep.region.config().capacity)-1U);
    const std::uint64_t offset=index*static_cast<std::uint64_t>(ep.region.stride());
    auto* bytes=static_cast<std::uint8_t*>(ep.region.data());
    return reinterpret_cast<SlotHeader*>(bytes+header_bytes+offset);
}
}

Status send_claim(Endpoint& ep,std::uint8_t*& payload) noexcept
{
    const std::uint32_t state=atomic(*ep.state).load(std::memory_order_acquire);
    if (state==static_cast<std::uint32_t>(State::aborted)) return Status::session_aborted;
    if (state==static_cast<std::uint32_t>(State::stopping) ||
        state==static_cast<std::uint32_t>(State::draining) ||
        state==static_cast<std::uint32_t>(State::stopped)) return Status::shutting_down;
    if (state!=static_cast<std::uint32_t>(State::running) || ep.claimed) return Status::invalid_state;
    const std::uint64_t position=ep.tail_local+ep.staged;
    const std::uint64_t head=atomic(*ep.head).load(std::memory_order_acquire);
    const std::uint64_t used=position-head;
    const std::uint32_t capacity=ep.region.config().capacity;
    if (used>capacity || used<ep.staged) return Status::protocol_error;
    if (used==capacity) { ++ep.would_blocks; return Status::would_block; }
    ep.claimed=true;
    hook(ep,HookPoint::before_slot_write);
    payload=reinterpret_cast<std::uint8_t*>(slot_at(ep,position))+sizeof(SlotHeader);
    return Status::ok;
}

Status send_stage(Endpoint& ep,std::uint32_t length) noexcept
{
    if (!ep.claimed) return Status::invalid_state;
    if (length==0 || length>ep.region.config().max_payload) return Status::invalid_argument;
    const std::uint64_t position=ep.tail_local+ep.staged;
    SlotHeader* slot=slot_at(ep,position);
    slot->sequence=position;
    slot->length=length;
    slot->reserved=0;
    ++ep.staged;
    ep.claimed=false;
    return Status::ok;
}

Status send_flush(Endpoint& ep) noexcept
{
    if (ep.claimed) return Status::invalid_state;
    if (ep.staged==0) return Status::ok;
    const std::uint64_t published=ep.tail_local+ep.staged;
    hook(ep,HookPoint::before_tail_publish);
    if (ep.region.config().notify==Notify::cond)
        atomic(*ep.tail).store(published,std::memory_order_seq_cst);
    else
        atomic(*ep.tail).store(published,std::memory_order_release);
    ep.tail_local=published;
    ep.staged=0;
    hook(ep,HookPoint::after_tail_publish);
    return notify_not_empty(ep);
}

void send_cancel(Endpoint& ep) noexcept { ep.claimed=false; }

Status recv_peek(Endpoint& ep,const std::uint8_t*& payload,std::uint32_t& length) noexcept
{
    // 先讀 state 才讀 tail，DRAINING 才能涵蓋 Producer 的最後一次發布。
    const std::uint32_t state=atomic(*ep.state).load(std::memory_order_acquire);
    if (state==static_cast<std::uint32_t>(State::aborted)) return Status::session_aborted;
    if ((state!=static_cast<std::uint32_t>(State::running) &&
         state!=static_cast<std::uint32_t>(State::stopping) &&
         state!=static_cast<std::uint32_t>(State::draining)) || ep.peeked) return Status::invalid_state;
    const std::uint64_t position=ep.head_local+ep.deferred;
    const std::uint64_t tail=atomic(*ep.tail).load(std::memory_order_acquire);
    const std::uint64_t available=tail-position;
    const std::uint32_t capacity=ep.region.config().capacity;
    if (ep.deferred>capacity || available>capacity-ep.deferred) return Status::protocol_error;
    if (available==0) {
        if (state==static_cast<std::uint32_t>(State::draining)) return Status::end_of_stream;
        ++ep.would_blocks;
        return Status::would_block;
    }
    hook(ep,HookPoint::before_slot_read);
    const volatile SlotHeader* slot=slot_at(ep,position);
    const std::uint64_t sequence=slot->sequence;
    const std::uint32_t local_length=slot->length;
    const std::uint32_t reserved=slot->reserved;
    if (sequence!=position || local_length==0 || local_length>ep.region.config().max_payload || reserved!=0)
        return Status::protocol_error;
    ep.peeked=true;
    payload=reinterpret_cast<const std::uint8_t*>(slot_at(ep,position))+sizeof(SlotHeader);
    length=local_length;
    return Status::ok;
}

Status recv_defer(Endpoint& ep) noexcept
{
    if (!ep.peeked) return Status::invalid_state;
    ++ep.deferred;
    ep.peeked=false;
    return Status::ok;
}

Status recv_flush(Endpoint& ep) noexcept
{
    if (ep.peeked) return Status::invalid_state;
    if (ep.deferred==0) return Status::ok;
    const std::uint64_t released=ep.head_local+ep.deferred;
    hook(ep,HookPoint::before_head_release);
    if (ep.region.config().notify==Notify::cond)
        atomic(*ep.head).store(released,std::memory_order_seq_cst);
    else
        atomic(*ep.head).store(released,std::memory_order_release);
    ep.head_local=released;
    ep.deferred=0;
    hook(ep,HookPoint::after_head_release);
    return notify_not_full(ep);
}

void recv_unpeek(Endpoint& ep) noexcept { ep.peeked=false; }
} // namespace ipc::detail

namespace ipc {
namespace {
Status prepare_endpoint(Region&& region,Role role,const WaitOptions& options,
                        std::unique_ptr<detail::Endpoint>& output) noexcept
{
    auto candidate=std::unique_ptr<detail::Endpoint>(new(std::nothrow) detail::Endpoint{});
    if (!candidate) return Status::system_error;
    candidate->region=std::move(region);
    candidate->role=role;
    candidate->options=options;
    if (candidate->options.wait_slice_ms==0) candidate->options.wait_slice_ms=50;
    candidate->head_local=candidate->region.config().initial_position;
    candidate->tail_local=candidate->region.config().initial_position;
    auto* header=static_cast<detail::Header*>(candidate->region.data());
    candidate->head=&header->head;
    candidate->tail=&header->tail;
    candidate->state=&header->lifecycle_state;
    candidate->ne_epoch=&header->not_empty_epoch;
    candidate->nf_epoch=&header->not_full_epoch;
    candidate->ne_waiters=&header->not_empty_waiters;
    candidate->nf_waiters=&header->not_full_waiters;
    std::uint32_t expected=0;
    auto& attached=role==Role::producer ? header->producer_attached : header->consumer_attached;
    if (!detail::atomic(attached).compare_exchange_strong(expected,1U,std::memory_order_acq_rel,
                                                         std::memory_order_acquire))
        return Status::invalid_state;
    detail::initialize_wait(*candidate);
    output=std::move(candidate);
    return Status::ok;
}

const Config& empty_config() noexcept
{
    static const Config config{};
    return config;
}
}

SendLease::~SendLease() { cancel(); }
SendLease::SendLease(SendLease&& other) noexcept
    : endpoint_(std::exchange(other.endpoint_,nullptr)),payload_(std::exchange(other.payload_,nullptr)) {}
SendLease& SendLease::operator=(SendLease&& other) noexcept
{
    if (this!=&other) {
        cancel();
        endpoint_=std::exchange(other.endpoint_,nullptr);
        payload_=std::exchange(other.payload_,nullptr);
    }
    return *this;
}
std::span<std::uint8_t> SendLease::bytes() const noexcept
{
    return endpoint_ ? std::span<std::uint8_t>{payload_,endpoint_->region.config().max_payload}
                     : std::span<std::uint8_t>{};
}
Status SendLease::stage(std::uint32_t length) noexcept
{
    if (!endpoint_) return Status::invalid_state;
    const Status status=detail::send_stage(*endpoint_,length);
    if (status==Status::ok) { endpoint_=nullptr; payload_=nullptr; }
    return status;
}
Status SendLease::commit(std::uint32_t length) noexcept
{
    auto* endpoint=endpoint_;
    const Status status=stage(length);
    return status==Status::ok ? detail::send_flush(*endpoint) : status;
}
void SendLease::cancel() noexcept
{
    if (endpoint_) detail::send_cancel(*endpoint_);
    endpoint_=nullptr;
    payload_=nullptr;
}

RecvLease::~RecvLease() { if (endpoint_) (void)defer(); }
RecvLease::RecvLease(RecvLease&& other) noexcept
    : endpoint_(std::exchange(other.endpoint_,nullptr)),payload_(std::exchange(other.payload_,nullptr)),
      length_(std::exchange(other.length_,0)) {}
RecvLease& RecvLease::operator=(RecvLease&& other) noexcept
{
    if (this!=&other) {
        if (endpoint_) (void)defer();
        endpoint_=std::exchange(other.endpoint_,nullptr);
        payload_=std::exchange(other.payload_,nullptr);
        length_=std::exchange(other.length_,0);
    }
    return *this;
}
Status RecvLease::defer() noexcept
{
    if (!endpoint_) return Status::invalid_state;
    const Status status=detail::recv_defer(*endpoint_);
    if (status==Status::ok) { endpoint_=nullptr; payload_=nullptr; length_=0; }
    return status;
}
Status RecvLease::release() noexcept
{
    auto* endpoint=endpoint_;
    const Status status=defer();
    return status==Status::ok ? detail::recv_flush(*endpoint) : status;
}
void RecvLease::unpeek() noexcept
{
    if (endpoint_) detail::recv_unpeek(*endpoint_);
    endpoint_=nullptr;
    payload_=nullptr;
    length_=0;
}

Producer::Producer() noexcept=default;
Producer::~Producer()=default;
Producer::Producer(Producer&&) noexcept=default;
Producer& Producer::operator=(Producer&&) noexcept=default;
Consumer::Consumer() noexcept=default;
Consumer::~Consumer()=default;
Consumer::Consumer(Consumer&&) noexcept=default;
Consumer& Consumer::operator=(Consumer&&) noexcept=default;

Status Producer::open_fd(int fd,const Generation& generation,const WaitOptions& options,Producer& output) noexcept
{
    if (output.endpoint_) return Status::invalid_state;
    Region region;
    const Status status=Region::open_fd(fd,generation,region);
    return status==Status::ok ? prepare_endpoint(std::move(region),Role::producer,options,output.endpoint_) : status;
}
Status Producer::open_memory(void* base,std::size_t size,const Generation& generation,
                            const WaitOptions& options,Producer& output) noexcept
{
    if (output.endpoint_) return Status::invalid_state;
    Region region;
    const Status status=Region::open_memory(base,size,generation,region);
    return status==Status::ok ? prepare_endpoint(std::move(region),Role::producer,options,output.endpoint_) : status;
}
Status Consumer::open_fd(int fd,const Generation& generation,const WaitOptions& options,Consumer& output) noexcept
{
    if (output.endpoint_) return Status::invalid_state;
    Region region;
    const Status status=Region::open_fd(fd,generation,region);
    return status==Status::ok ? prepare_endpoint(std::move(region),Role::consumer,options,output.endpoint_) : status;
}
Status Consumer::open_memory(void* base,std::size_t size,const Generation& generation,
                            const WaitOptions& options,Consumer& output) noexcept
{
    if (output.endpoint_) return Status::invalid_state;
    Region region;
    const Status status=Region::open_memory(base,size,generation,region);
    return status==Status::ok ? prepare_endpoint(std::move(region),Role::consumer,options,output.endpoint_) : status;
}

Status Producer::claim(SendLease& lease) noexcept
{
    if (!endpoint_ || lease) return Status::invalid_state;
    std::uint8_t* payload=nullptr;
    const Status status=detail::send_claim(*endpoint_,payload);
    if (status==Status::ok) { lease.endpoint_=endpoint_.get(); lease.payload_=payload; }
    return status;
}
Status Producer::flush() noexcept
{
    return endpoint_ ? detail::send_flush(*endpoint_) : Status::invalid_state;
}
Status Producer::try_send(std::span<const std::uint8_t> data) noexcept
{
    if (!endpoint_) return Status::invalid_state;
    if (data.empty() || data.size()>endpoint_->region.config().max_payload || data.data()==nullptr)
        return Status::invalid_argument;
    std::uint8_t* payload=nullptr;
    Status status=detail::send_claim(*endpoint_,payload);
    if (status!=Status::ok) return status;
    std::memcpy(payload,data.data(),data.size());
    status=detail::send_stage(*endpoint_,static_cast<std::uint32_t>(data.size()));
    if (status!=Status::ok) { detail::send_cancel(*endpoint_); return status; }
    return detail::send_flush(*endpoint_);
}
Status Consumer::peek(RecvLease& lease) noexcept
{
    if (!endpoint_ || lease) return Status::invalid_state;
    const std::uint8_t* payload=nullptr;
    std::uint32_t length=0;
    const Status status=detail::recv_peek(*endpoint_,payload,length);
    if (status==Status::ok) {
        lease.endpoint_=endpoint_.get(); lease.payload_=payload; lease.length_=length;
    }
    return status;
}
Status Consumer::flush_release() noexcept
{
    return endpoint_ ? detail::recv_flush(*endpoint_) : Status::invalid_state;
}
Status Consumer::try_recv(std::span<std::uint8_t> data,std::uint32_t& length) noexcept
{
    if (!endpoint_) return Status::invalid_state;
    const std::uint8_t* payload=nullptr;
    std::uint32_t local_length=0;
    Status status=detail::recv_peek(*endpoint_,payload,local_length);
    if (status!=Status::ok) return status;
    if (local_length>data.size() || data.data()==nullptr) {
        detail::recv_unpeek(*endpoint_);
        return Status::invalid_argument;
    }
    std::memcpy(data.data(),payload,local_length);
    status=detail::recv_defer(*endpoint_);
    if (status!=Status::ok) return status;
    status=detail::recv_flush(*endpoint_);
    if (status==Status::ok) length=local_length;
    return status;
}

WaitStats Producer::wait_stats() const noexcept { return endpoint_ ? endpoint_->stats : WaitStats{}; }
WaitStats Consumer::wait_stats() const noexcept { return endpoint_ ? endpoint_->stats : WaitStats{}; }
bool Consumer::take_wait_wake() noexcept
{
    if (!endpoint_) return false;
    return std::exchange(endpoint_->stats.woke_from_futex,false);
}
std::uint64_t Producer::would_block() const noexcept { return endpoint_ ? endpoint_->would_blocks : 0; }
std::uint64_t Consumer::would_block() const noexcept { return endpoint_ ? endpoint_->would_blocks : 0; }
std::uint32_t Producer::staged_count() const noexcept { return endpoint_ ? endpoint_->staged : 0; }
std::uint32_t Consumer::deferred_count() const noexcept { return endpoint_ ? endpoint_->deferred : 0; }
std::uint32_t Producer::bench_phase() const noexcept
{
    if (!endpoint_) return 0;
    auto* header=static_cast<detail::Header*>(endpoint_->region.data());
    return detail::atomic(header->bench_phase).load(std::memory_order_relaxed);
}
std::uint32_t Consumer::bench_phase() const noexcept
{
    if (!endpoint_) return 0;
    auto* header=static_cast<detail::Header*>(endpoint_->region.data());
    return detail::atomic(header->bench_phase).load(std::memory_order_relaxed);
}
const Config& Producer::config() const noexcept { return endpoint_ ? endpoint_->region.config() : empty_config(); }
const Config& Consumer::config() const noexcept { return endpoint_ ? endpoint_->region.config() : empty_config(); }
void detail::RuntimeAccess::set_crash(Producer& port,HookPoint point,std::uint64_t n) noexcept
{
    if(port.endpoint_) {
        port.endpoint_->crash_enabled=n!=0;
        port.endpoint_->crash_point=point;
        port.endpoint_->crash_n=n;
        port.endpoint_->crash_wait_count=0;
    }
}
void detail::RuntimeAccess::set_crash(Consumer& port,HookPoint point,std::uint64_t n) noexcept
{
    if(port.endpoint_) {
        port.endpoint_->crash_enabled=n!=0;
        port.endpoint_->crash_point=point;
        port.endpoint_->crash_n=n;
        port.endpoint_->crash_wait_count=0;
    }
}
std::uint32_t detail::RuntimeAccess::state(const Producer& port) noexcept
{
    return port.endpoint_?atomic(*port.endpoint_->state).load(std::memory_order_acquire):0;
}
std::uint32_t detail::RuntimeAccess::state(const Consumer& port) noexcept
{
    return port.endpoint_?atomic(*port.endpoint_->state).load(std::memory_order_acquire):0;
}
} // namespace ipc
