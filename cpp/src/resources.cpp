#include "ipc.hpp"
#include "layout.hpp"
#include "system.hpp"

#include <cerrno>
#include <climits>
#include <cstring>
#include <fcntl.h>
#include <limits>
#include <new>
#include <sys/mman.h>
#include <utility>

namespace ipc {
namespace {
constexpr std::array<std::uint8_t,8> magic{'S','I','P','C','0','0','0','1'};

bool aligned(const void* base) noexcept
{
    return base!=nullptr && reinterpret_cast<std::uintptr_t>(base)%64U==0;
}

Status inspect(void* base,std::size_t source_size,const Generation& generation,
               Config& config,std::uint32_t& stride) noexcept
{
    auto& header=*static_cast<detail::Header*>(base);
    // 每個共享值先讀成區域快照，後面的範圍計算不再讀取 header。
    std::array<std::uint8_t,8> observed_magic{};
    for (std::size_t i=0;i<observed_magic.size();++i)
        observed_magic[i]=detail::atomic(header.magic[i]).load(std::memory_order_relaxed);
    if (observed_magic!=magic) return Status::abi_mismatch;
    const auto abi=detail::atomic(header.abi_version).load(std::memory_order_relaxed);
    if (abi!=1) return Status::abi_mismatch;
    const auto header_size=detail::atomic(header.header_size).load(std::memory_order_relaxed);
    if (header_size!=header_bytes) return Status::abi_mismatch;
    Generation observed_generation{};
    for (std::size_t i=0;i<generation.size();++i)
        observed_generation[i]=detail::atomic(header.generation[i]).load(std::memory_order_relaxed);
    if (observed_generation!=generation) return Status::abi_mismatch;
    const auto capacity=detail::atomic(header.capacity).load(std::memory_order_relaxed);
    const auto payload=detail::atomic(header.max_payload).load(std::memory_order_relaxed);
    const auto observed_stride=detail::atomic(header.slot_stride).load(std::memory_order_relaxed);
    const auto total=detail::atomic(header.total_bytes).load(std::memory_order_relaxed);
    const auto flags=detail::atomic(header.flags).load(std::memory_order_relaxed);
    const auto notify=detail::atomic(header.notify_mode).load(std::memory_order_relaxed);
    const auto position=detail::atomic(header.initial_position).load(std::memory_order_relaxed);
    Config candidate{capacity,payload,static_cast<Notify>(notify),flags,position};
    std::uint32_t expected_stride=0;
    std::size_t expected_size=0;
    if (layout_size(candidate,expected_stride,expected_size)!=Status::ok
        || observed_stride!=expected_stride || total!=expected_size || total!=source_size)
        return Status::abi_mismatch;
    const auto state=detail::atomic(header.lifecycle_state).load(std::memory_order_acquire);
    if (state!=static_cast<std::uint32_t>(State::ready)) return Status::invalid_state;
    config=candidate;
    stride=expected_stride;
    return Status::ok;
}
} // namespace

UniqueFd::~UniqueFd() { reset(); }
UniqueFd::UniqueFd(UniqueFd&& other) noexcept : fd_(other.release()) {}
UniqueFd& UniqueFd::operator=(UniqueFd&& other) noexcept
{
    if (this!=&other) reset(other.release());
    return *this;
}
int UniqueFd::release() noexcept { return std::exchange(fd_,-1); }
void UniqueFd::reset(int fd) noexcept
{
    if (fd_==fd) return;
    const int old=std::exchange(fd_,fd);
    if (old>=0) {
        const int error=errno;
        (void)sys::close(old);
        errno=error;
    }
}

Mapping::~Mapping() { reset(); }
Mapping::Mapping(Mapping&& other) noexcept
    : base_(std::exchange(other.base_,nullptr)),size_(std::exchange(other.size_,0)),
      owns_(std::exchange(other.owns_,false)) {}
Mapping& Mapping::operator=(Mapping&& other) noexcept
{
    if (this!=&other) {
        reset();
        base_=std::exchange(other.base_,nullptr);
        size_=std::exchange(other.size_,0);
        owns_=std::exchange(other.owns_,false);
    }
    return *this;
}
void Mapping::reset() noexcept
{
    if (owns_ && base_!=nullptr) {
        const int error=errno;
        (void)sys::munmap(base_,size_);
        errno=error;
    }
    base_=nullptr;
    size_=0;
    owns_=false;
}

Status layout_size(const Config& config,std::uint32_t& stride,std::size_t& size) noexcept
{
    const auto capacity=config.capacity;
    const auto payload=config.max_payload;
    if (capacity<2 || capacity>65536 || (capacity&(capacity-1U))!=0
        || payload<payload_min || payload>payload_max || config.flags!=0
        || static_cast<std::uint32_t>(config.notify)>2)
        return Status::invalid_argument;
    const std::uint32_t candidate_stride=(16U+payload+63U)&~std::uint32_t{63};
    const std::uint64_t candidate_size=header_bytes+static_cast<std::uint64_t>(capacity)*candidate_stride;
    if (candidate_size>std::numeric_limits<std::size_t>::max()) return Status::invalid_argument;
    stride=candidate_stride;
    size=static_cast<std::size_t>(candidate_size);
    return Status::ok;
}

Status initialize_memory(void* base,std::size_t size,const Config& config,const Generation& generation) noexcept
{
    std::uint32_t stride=0;
    std::size_t expected_size=0;
    if (!aligned(base) || layout_size(config,stride,expected_size)!=Status::ok || size!=expected_size)
        return Status::invalid_argument;
    std::memset(base,0,size);
    auto* header=std::construct_at(static_cast<detail::Header*>(base));
    header->magic=magic;
    header->abi_version=1;
    header->header_size=static_cast<std::uint32_t>(header_bytes);
    header->generation=generation;
    header->capacity=config.capacity;
    header->max_payload=config.max_payload;
    header->slot_stride=stride;
    header->flags=config.flags;
    header->total_bytes=size;
    header->notify_mode=static_cast<std::uint32_t>(config.notify);
    header->initial_position=config.initial_position;
    detail::atomic(header->head).store(config.initial_position,std::memory_order_relaxed);
    detail::atomic(header->tail).store(config.initial_position,std::memory_order_relaxed);
    auto* slots=static_cast<std::byte*>(base)+header_bytes;
    for (std::uint64_t i=0;i<config.capacity;++i)
        (void)std::construct_at(reinterpret_cast<detail::SlotHeader*>(slots+i*stride));
    detail::atomic(header->lifecycle_state).store(static_cast<std::uint32_t>(State::ready),
                                                std::memory_order_release);
    return Status::ok;
}

Status Region::open_memory(void* base,std::size_t size,const Generation& generation,Region& out) noexcept
{
    if (out.data()!=nullptr) return Status::invalid_state;
    if (!aligned(base) || size<header_bytes) return Status::abi_mismatch;
    Config config;
    std::uint32_t stride=0;
    const auto status=inspect(base,size,generation,config,stride);
    if (status!=Status::ok) return status;
    Region candidate;
    candidate.mapping_=Mapping{base,size,false};
    candidate.config_=config;
    candidate.stride_=stride;
    candidate.generation_=generation;
    out=std::move(candidate);
    return Status::ok;
}

Status Region::open_fd(int fd,const Generation& generation,Region& out) noexcept
{
    if (out.data()!=nullptr) return Status::invalid_state;
    const int seals=sys::fcntl(fd,F_GET_SEALS);
    constexpr int required=F_SEAL_SHRINK|F_SEAL_GROW;
    if (seals<0 || (seals&required)!=required || (seals&F_SEAL_WRITE)!=0)
        return Status::abi_mismatch;
    struct stat file{};
    if (sys::fstat(fd,&file)!=0 || file.st_size<static_cast<off_t>(header_bytes))
        return Status::abi_mismatch;
    const auto source_size=static_cast<std::uint64_t>(file.st_size);
    if (source_size>std::numeric_limits<std::size_t>::max()) return Status::abi_mismatch;
    void* prefix_address=sys::mmap(nullptr,header_bytes,PROT_READ,MAP_SHARED|MAP_POPULATE,fd,0);
    if (prefix_address==MAP_FAILED) return Status::system_error;
    Mapping prefix{prefix_address,header_bytes,true};
    Config config;
    std::uint32_t stride=0;
    const auto status=inspect(prefix.data(),static_cast<std::size_t>(source_size),generation,config,stride);
    if (status!=Status::ok) return status;
    // 第二次映射沿用第一次檢查的私有快照，不能重新信任共享 header。
    void* full_address=sys::mmap(nullptr,static_cast<std::size_t>(source_size),PROT_READ|PROT_WRITE,
                                 MAP_SHARED|MAP_POPULATE,fd,0);
    if (full_address==MAP_FAILED) return Status::system_error;
    Region candidate;
    candidate.mapping_=Mapping{full_address,static_cast<std::size_t>(source_size),true};
    candidate.config_=config;
    candidate.stride_=stride;
    candidate.generation_=generation;
    out=std::move(candidate);
    return Status::ok;
}

Status Session::create(const Config& config,Session& out) noexcept
{
    if (out.data()!=nullptr || out.memfd()>=0) return Status::invalid_state;
    std::uint32_t stride=0;
    std::size_t size=0;
    if (layout_size(config,stride,size)!=Status::ok) return Status::invalid_argument;
    UniqueFd fd{sys::memfd_create("ipc_lab",MFD_CLOEXEC|MFD_ALLOW_SEALING)};
    if (fd.get()<0 || sys::ftruncate(fd.get(),static_cast<off_t>(size))!=0
        || sys::posix_fallocate(fd.get(),0,static_cast<off_t>(size))!=0
        || sys::fcntl(fd.get(),F_ADD_SEALS,F_SEAL_SHRINK|F_SEAL_GROW|F_SEAL_SEAL)!=0)
        return Status::system_error;
    void* address=sys::mmap(nullptr,size,PROT_READ|PROT_WRITE,MAP_SHARED|MAP_POPULATE,fd.get(),0);
    if (address==MAP_FAILED) return Status::system_error;
    Mapping mapping{address,size,true};
    Generation generation{};
    std::size_t filled=0;
    while (filled<generation.size()) {
        const auto n=sys::getrandom(generation.data()+filled,generation.size()-filled,0);
        if (n<0 && errno==EINTR) continue;
        if (n<=0) return Status::system_error;
        filled+=static_cast<std::size_t>(n);
    }
    const auto status=initialize_memory(mapping.data(),mapping.size(),config,generation);
    if (status!=Status::ok) return status;
    out.fd_=std::move(fd);
    out.mapping_=std::move(mapping);
    out.generation_=generation;
    return Status::ok;
}

Status Session::set_state(State state) noexcept
{
    if (data()==nullptr) return Status::invalid_state;
    if (static_cast<std::uint32_t>(state)>static_cast<std::uint32_t>(State::aborted))
        return Status::invalid_argument;
    auto& header=*static_cast<detail::Header*>(data());
    detail::atomic(header.lifecycle_state).store(static_cast<std::uint32_t>(state),std::memory_order_release);
    (void)detail::atomic(header.not_empty_epoch).fetch_add(1,std::memory_order_release);
    (void)detail::atomic(header.not_full_epoch).fetch_add(1,std::memory_order_release);
    const int first=sys::futex_wake(&header.not_empty_epoch,INT_MAX);
    const int first_error=errno;
    // 即使第一端失敗，也要通知另一端；已發布的狀態不可回滾。
    const int second=sys::futex_wake(&header.not_full_epoch,INT_MAX);
    if (first<0) { errno=first_error; return Status::system_error; }
    return second<0?Status::system_error:Status::ok;
}
Status Session::abort(std::uint32_t reason) noexcept
{
    if (data()==nullptr) return Status::invalid_state;
    auto& header=*static_cast<detail::Header*>(data());
    detail::atomic(header.abort_reason).store(reason,std::memory_order_relaxed);
    return set_state(State::aborted);
}
void Session::set_bench_phase(std::uint32_t phase) noexcept
{
    if (data()!=nullptr)
        detail::atomic(static_cast<detail::Header*>(data())->bench_phase).store(phase,std::memory_order_relaxed);
}
void Session::set_epochs(std::uint32_t epoch) noexcept
{
    if (data()!=nullptr) {
        auto& header=*static_cast<detail::Header*>(data());
        detail::atomic(header.not_empty_epoch).store(epoch,std::memory_order_relaxed);
        detail::atomic(header.not_full_epoch).store(epoch,std::memory_order_relaxed);
    }
}
std::uint64_t Session::head() const noexcept
{
    return data()==nullptr ? 0 : detail::atomic(static_cast<detail::Header*>(data())->head).load(std::memory_order_acquire);
}
std::uint64_t Session::tail() const noexcept
{
    return data()==nullptr ? 0 : detail::atomic(static_cast<detail::Header*>(data())->tail).load(std::memory_order_acquire);
}
} // namespace ipc
