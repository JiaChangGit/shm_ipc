#pragma once

#include "ipc.hpp"
#include <atomic>
#include <bit>
#include <type_traits>

namespace ipc::detail {
struct alignas(64) Header {
    std::array<std::uint8_t,8> magic;
    std::uint32_t abi_version,header_size;
    Generation generation;
    std::uint32_t capacity,max_payload,slot_stride,flags;
    std::uint64_t total_bytes;
    std::uint32_t notify_mode,reserved;
    std::uint64_t initial_position;
    std::array<std::byte,0x80-0x48> pad048;
    std::uint32_t lifecycle_state,abort_reason,bench_phase;
    std::array<std::byte,0x100-0x8c> pad08c;
    std::uint64_t head;
    std::array<std::byte,0x180-0x108> pad108;
    std::uint64_t tail;
    std::array<std::byte,0x200-0x188> pad188;
    std::uint32_t not_empty_epoch;
    std::array<std::byte,0x240-0x204> pad204;
    std::uint32_t not_empty_waiters;
    std::array<std::byte,0x280-0x244> pad244;
    std::uint32_t not_full_epoch;
    std::array<std::byte,0x2c0-0x284> pad284;
    std::uint32_t not_full_waiters;
    std::array<std::byte,0x300-0x2c4> pad2c4;
    std::uint32_t producer_attached;
    std::array<std::byte,0x340-0x304> pad304;
    std::uint32_t consumer_attached;
    std::array<std::byte,0x1000-0x344> pad344;
};
struct SlotHeader {
    std::uint64_t sequence;
    std::uint32_t length,reserved;
};

template<class T> [[nodiscard]] std::atomic_ref<T> atomic(T& value) noexcept
{ return std::atomic_ref<T>{value}; }

static_assert(std::endian::native==std::endian::little);
static_assert(std::is_standard_layout_v<Header> && std::is_trivially_copyable_v<Header>);
static_assert(sizeof(Header)==4096 && alignof(Header)==64);
static_assert(sizeof(SlotHeader)==16 && alignof(SlotHeader)==8);
static_assert(std::atomic_ref<std::uint32_t>::is_always_lock_free);
static_assert(std::atomic_ref<std::uint64_t>::is_always_lock_free);
static_assert(std::atomic_ref<std::uint32_t>::required_alignment<=4);
static_assert(std::atomic_ref<std::uint64_t>::required_alignment<=8);
#define IPC_CPP_OFFSET(field,offset) static_assert(offsetof(Header,field)==offset)
IPC_CPP_OFFSET(magic,0x000); IPC_CPP_OFFSET(abi_version,0x008);
IPC_CPP_OFFSET(header_size,0x00c); IPC_CPP_OFFSET(generation,0x010);
IPC_CPP_OFFSET(capacity,0x020); IPC_CPP_OFFSET(max_payload,0x024);
IPC_CPP_OFFSET(slot_stride,0x028); IPC_CPP_OFFSET(flags,0x02c);
IPC_CPP_OFFSET(total_bytes,0x030); IPC_CPP_OFFSET(notify_mode,0x038);
IPC_CPP_OFFSET(reserved,0x03c); IPC_CPP_OFFSET(initial_position,0x040);
IPC_CPP_OFFSET(lifecycle_state,0x080); IPC_CPP_OFFSET(abort_reason,0x084);
IPC_CPP_OFFSET(bench_phase,0x088); IPC_CPP_OFFSET(head,0x100);
IPC_CPP_OFFSET(tail,0x180); IPC_CPP_OFFSET(not_empty_epoch,0x200);
IPC_CPP_OFFSET(not_empty_waiters,0x240); IPC_CPP_OFFSET(not_full_epoch,0x280);
IPC_CPP_OFFSET(not_full_waiters,0x2c0); IPC_CPP_OFFSET(producer_attached,0x300);
IPC_CPP_OFFSET(consumer_attached,0x340);
#undef IPC_CPP_OFFSET
static_assert(offsetof(SlotHeader,sequence)==0 && offsetof(SlotHeader,length)==8
              && offsetof(SlotHeader,reserved)==12);
} // namespace ipc::detail
