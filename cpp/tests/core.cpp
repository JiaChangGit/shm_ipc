#include "ipc.hpp"
#include "layout.hpp"
#include "selftest.hpp"
#include "system.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <iostream>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <sys/mman.h>
#include <thread>
#include <type_traits>
#include <utility>

namespace {
using ipc::Status;
using ipc::detail::Header;
using ipc::detail::atomic;

#define CHECK(expression) do { if (!(expression)) { \
    std::cerr<<"FAIL "<<__func__<<":"<<__LINE__<<" "<<#expression<<"\n"; return false; } } while(false)

template<class T> constexpr bool move_owner = !std::is_copy_constructible_v<T>
    && !std::is_copy_assignable_v<T> && std::is_nothrow_move_constructible_v<T>
    && std::is_nothrow_move_assignable_v<T> && std::is_nothrow_destructible_v<T>;
static_assert(move_owner<ipc::UniqueFd> && move_owner<ipc::Mapping> && move_owner<ipc::Region>);
static_assert(move_owner<ipc::Session> && move_owner<ipc::Producer> && move_owner<ipc::Consumer>);
static_assert(move_owner<ipc::SendLease> && move_owner<ipc::RecvLease>);
static_assert(noexcept(std::declval<ipc::Producer&>().try_send({})));
static_assert(noexcept(std::declval<ipc::Consumer&>().peek(std::declval<ipc::RecvLease&>())));

struct Pair {
    ipc::Session session;
    ipc::Producer producer;
    ipc::Consumer consumer;
    bool start(std::uint32_t capacity=4,std::uint32_t payload=64,
               std::uint64_t initial=0,ipc::Notify mode=ipc::Notify::poll) {
        const ipc::Config cfg{capacity,payload,mode,0,initial};
        return ipc::Session::create(cfg,session)==Status::ok
            && ipc::Producer::open_fd(session.memfd(),session.generation(),{},producer)==Status::ok
            && ipc::Consumer::open_fd(session.memfd(),session.generation(),{},consumer)==Status::ok
            && session.set_state(ipc::State::running)==Status::ok;
    }
    Header& header() { return *static_cast<Header*>(session.data()); }
    ipc::detail::SlotHeader& slot(std::uint64_t position=0) {
        const auto index=position&static_cast<std::uint64_t>(header().capacity-1U);
        auto* base=static_cast<std::byte*>(session.data());
        return *reinterpret_cast<ipc::detail::SlotHeader*>(base+ipc::header_bytes+index*header().slot_stride);
    }
};

struct Free { void operator()(void* p) const noexcept { std::free(p); } };
struct Image {
    std::unique_ptr<void,Free> bytes;
    std::size_t size=0;
    std::uint32_t stride=0;
    ipc::Generation generation{1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16};
    ipc::Config config{4,64,ipc::Notify::poll,0,0};
    bool initialize() {
        if(ipc::layout_size(config,stride,size)!=Status::ok) return false;
        if(!bytes) bytes.reset(std::aligned_alloc(64,size));
        return bytes && ipc::initialize_memory(bytes.get(),size,config,generation)==Status::ok;
    }
    Header& header() { return *static_cast<Header*>(bytes.get()); }
};

bool U1() {
    for(const auto& [payload,stride]:std::array<std::pair<std::uint32_t,std::uint32_t>,3>{{{64,128},{256,320},{4096,4160}}}) {
        ipc::Config cfg{4,payload,ipc::Notify::poll,0,0};
        std::uint32_t actual=0;
        std::size_t bytes=0;
        CHECK(ipc::layout_size(cfg,actual,bytes)==Status::ok);
        CHECK(actual==stride && bytes==4096+std::size_t{4}*stride);
    }
    for(const auto capacity:std::array<std::uint32_t,4>{0,1,3,65537}) {
        ipc::Config cfg{capacity,64,ipc::Notify::poll,0,0};
        std::uint32_t stride=0;std::size_t bytes=0;
        CHECK(ipc::layout_size(cfg,stride,bytes)==Status::invalid_argument);
    }
    ipc::Config maximum{65536,4096,ipc::Notify::poll,0,0};
    std::uint32_t stride=0;std::size_t bytes=0;
    CHECK(ipc::layout_size(maximum,stride,bytes)==Status::ok && bytes==272633856);
    const auto before=ipc::sys::count();
    {
        ipc::UniqueFd first{ipc::sys::memfd_create("cpp-raii-unit",MFD_CLOEXEC|MFD_ALLOW_SEALING)};
        CHECK(first.get()>=0);
        first.reset(first.get());
        CHECK(ipc::sys::fcntl(first.get(),F_GETFD)>=0);
        const int number=first.get();
        ipc::UniqueFd second{std::move(first)};
        CHECK(first.get()==-1 && second.get()==number);
    }
    CHECK(ipc::sys::count()==before+3); // 建立、查詢、close 各一次；self-reset 與 moved-from 不關閉。
    Image image;CHECK(image.initialize());
    ipc::Region region;
    CHECK(ipc::Region::open_memory(image.bytes.get(),image.size,image.generation,region)==Status::ok);
    ipc::Region moved{std::move(region)};
    CHECK(region.data()==nullptr && moved.data()==image.bytes.get());
    ipc::Session session;
    CHECK(ipc::Session::create(image.config,session)==Status::ok);
    const int fd=session.memfd();
    ipc::Session new_owner{std::move(session)};
    CHECK(session.memfd()==-1 && session.data()==nullptr && new_owner.memfd()==fd);
    return true;
}

bool U2() {
    struct Mutation { const char* name; void(*apply)(Header&); };
    const std::array mutations{
        Mutation{"magic",[](Header& h){h.magic[0]^=1;}},
        Mutation{"abi",[](Header& h){h.abi_version=2;}},
        Mutation{"header_size",[](Header& h){h.header_size=4095;}},
        Mutation{"generation",[](Header& h){h.generation[0]^=1;}},
        Mutation{"capacity_zero",[](Header& h){h.capacity=0;}},
        Mutation{"capacity_non_power",[](Header& h){h.capacity=3;}},
        Mutation{"capacity_large",[](Header& h){h.capacity=65537;}},
        Mutation{"payload_small",[](Header& h){h.max_payload=63;}},
        Mutation{"payload_large",[](Header& h){h.max_payload=4097;}},
        Mutation{"stride",[](Header& h){h.slot_stride+=64;}},
        Mutation{"total_bytes",[](Header& h){++h.total_bytes;}},
        Mutation{"flags",[](Header& h){h.flags=1;}},
        Mutation{"notify",[](Header& h){h.notify_mode=3;}}
    };
    Image image;
    for(const auto& mutation:mutations) {
        CHECK(image.initialize());
        mutation.apply(image.header());
        ipc::Region region;
        const auto result=ipc::Region::open_memory(image.bytes.get(),image.size,image.generation,region);
        if(result!=Status::abi_mismatch) {
            std::cerr<<"FAIL U2 field="<<mutation.name<<" status="<<static_cast<int>(result)<<"\n";
            return false;
        }
    }
    CHECK(image.initialize());
    atomic(image.header().lifecycle_state).store(static_cast<std::uint32_t>(ipc::State::running));
    ipc::Region nonready;
    CHECK(ipc::Region::open_memory(image.bytes.get(),image.size,image.generation,nonready)==Status::invalid_state);
    CHECK(image.initialize());
    ipc::Region unaligned,short_image;
    CHECK(ipc::Region::open_memory(static_cast<std::byte*>(image.bytes.get())+1,image.size,image.generation,unaligned)==Status::abi_mismatch);
    CHECK(ipc::Region::open_memory(image.bytes.get(),4095,image.generation,short_image)==Status::abi_mismatch);
    ipc::UniqueFd unsealed{ipc::sys::memfd_create("cpp-unsealed-unit",MFD_CLOEXEC|MFD_ALLOW_SEALING)};
    CHECK(unsealed.get()>=0 && ipc::sys::ftruncate(unsealed.get(),static_cast<off_t>(image.size))==0);
    ipc::Region rejected;
    CHECK(ipc::Region::open_fd(unsealed.get(),image.generation,rejected)==Status::abi_mismatch);
    CHECK(ipc::sys::fcntl(unsealed.get(),F_ADD_SEALS,F_SEAL_SHRINK|F_SEAL_GROW|F_SEAL_WRITE|F_SEAL_SEAL)==0);
    ipc::Region write_sealed;
    CHECK(ipc::Region::open_fd(unsealed.get(),image.generation,write_sealed)==Status::abi_mismatch);
    return true;
}

bool U3() {
    ipc::Session session;
    CHECK(ipc::Session::create({4,64,ipc::Notify::poll,0,0},session)==Status::ok);
    {
        ipc::Producer first;
        CHECK(ipc::Producer::open_fd(session.memfd(),session.generation(),{},first)==Status::ok);
    }
    ipc::Producer duplicate;
    CHECK(ipc::Producer::open_fd(session.memfd(),session.generation(),{},duplicate)==Status::invalid_state);
    ipc::Consumer consumer,second_consumer;
    CHECK(ipc::Consumer::open_fd(session.memfd(),session.generation(),{},consumer)==Status::ok);
    CHECK(ipc::Consumer::open_fd(session.memfd(),session.generation(),{},second_consumer)==Status::invalid_state);
    return true;
}

bool U4() {
    for(const auto mode:{ipc::Notify::poll,ipc::Notify::always,ipc::Notify::cond}) {
        Pair pair;CHECK(pair.start(4,64,0,mode));
        for(std::uint8_t i=0;i<4;++i) {
            const std::array value{i};CHECK(pair.producer.try_send(value)==Status::ok);
        }
        const std::array<std::uint8_t,1> extra{99};
        CHECK(pair.producer.try_send(extra)==Status::would_block);
        for(std::uint8_t i=0;i<4;++i) {
            std::array<std::uint8_t,1> output{};std::uint32_t length=0;
            CHECK(pair.consumer.try_recv(output,length)==Status::ok && length==1 && output[0]==i);
        }
        std::array<std::uint8_t,1> output{};std::uint32_t length=0;
        CHECK(pair.consumer.try_recv(output,length)==Status::would_block);
        CHECK(pair.session.head()==4 && pair.session.tail()==4);
    }
    return true;
}

bool U5() {
    for(const auto initial:{std::uint64_t{0},(std::uint64_t{1}<<32)-5}) {
        Pair pair;CHECK(pair.start(4,64,initial));
        for(std::uint64_t i=0;i<10000;++i) {
            std::array<std::uint8_t,8> input{},output{};
            ipc::test::put_le64(input,initial+i);
            CHECK(pair.producer.try_send(input)==Status::ok);
            std::uint32_t length=0;
            CHECK(pair.consumer.try_recv(output,length)==Status::ok && length==8 && input==output);
        }
        CHECK(pair.session.head()==initial+10000 && pair.session.tail()==initial+10000);
    }
    return true;
}

bool U6() {
    Pair pair;CHECK(pair.start());
    const std::array<std::uint8_t,65> too_large{};
    CHECK(pair.producer.try_send({})==Status::invalid_argument);
    CHECK(pair.producer.try_send(too_large)==Status::invalid_argument);
    CHECK(pair.session.tail()==0 && pair.session.head()==0);
    const std::array<std::uint8_t,4> input{1,2,3,4};
    CHECK(pair.producer.try_send(input)==Status::ok);
    std::array<std::uint8_t,3> small{};std::uint32_t length=77;
    CHECK(pair.consumer.try_recv(small,length)==Status::invalid_argument);
    CHECK(pair.session.head()==0 && length==77);
    std::array<std::uint8_t,4> correct{};
    CHECK(pair.consumer.try_recv(correct,length)==Status::ok && correct==input && length==4);
    return true;
}

bool U7() {
    Pair pair;CHECK(pair.start());
    std::optional<ipc::Producer> moved_owner;
    std::optional<ipc::Consumer> moved_consumer;
    ipc::SendLease send,other_send;
    CHECK(send.stage(1)==Status::invalid_state);
    CHECK(pair.producer.claim(send)==Status::ok);
    auto* first=send.bytes().data();
    CHECK(pair.producer.claim(other_send)==Status::invalid_state);
    CHECK(pair.producer.flush()==Status::invalid_state);
    CHECK(send.stage(0)==Status::invalid_argument && send);
    send.cancel();
    CHECK(pair.producer.claim(send)==Status::ok && send.bytes().data()==first);
    send.bytes()[0]=42;
    ipc::SendLease moved_send{std::move(send)};
    CHECK(!send && moved_send);
    moved_owner.emplace(std::move(pair.producer));
    CHECK(moved_send.commit(1)==Status::ok);
    CHECK(pair.producer.flush()==Status::invalid_state);
    ipc::RecvLease received,other_recv;
    CHECK(received.defer()==Status::invalid_state);
    CHECK(pair.consumer.peek(received)==Status::ok);
    const auto* first_read=received.bytes().data();
    CHECK(pair.consumer.peek(other_recv)==Status::invalid_state);
    CHECK(pair.consumer.flush_release()==Status::invalid_state);
    received.unpeek();
    CHECK(pair.consumer.peek(received)==Status::ok && received.bytes().data()==first_read);
    ipc::RecvLease moved_recv{std::move(received)};
    moved_consumer.emplace(std::move(pair.consumer));
    CHECK(!received && moved_recv.bytes()[0]==42);
    CHECK(moved_recv.release()==Status::ok);
    CHECK(pair.consumer.flush_release()==Status::invalid_state);
    CHECK(pair.session.head()==1);
    // 解構 SendLease 取消 claim；解構 RecvLease 只 defer，不發布 head。
    {
        ipc::SendLease abandoned;
        CHECK(moved_owner->claim(abandoned)==Status::ok);
        abandoned.bytes()[0]=91;
    }
    ipc::SendLease again;
    CHECK(moved_owner->claim(again)==Status::ok);
    again.bytes()[0]=17;
    CHECK(again.commit(1)==Status::ok);
    {
        ipc::RecvLease borrowed;
        CHECK(moved_consumer->peek(borrowed)==Status::ok && borrowed.bytes()[0]==17);
    }
    CHECK(moved_consumer->deferred_count()==1 && pair.session.head()==1);
    CHECK(moved_consumer->flush_release()==Status::ok && pair.session.head()==2);
    return true;
}

bool U8() {
    struct Entry {ipc::State state;Status send,recv;};
    const std::array entries{
        Entry{ipc::State::init,Status::invalid_state,Status::invalid_state},
        Entry{ipc::State::ready,Status::invalid_state,Status::invalid_state},
        Entry{ipc::State::running,Status::ok,Status::would_block},
        Entry{ipc::State::stopping,Status::shutting_down,Status::would_block},
        Entry{ipc::State::draining,Status::shutting_down,Status::end_of_stream},
        Entry{ipc::State::stopped,Status::shutting_down,Status::invalid_state},
        Entry{ipc::State::aborted,Status::session_aborted,Status::session_aborted}};
    for(const auto& entry:entries) {
        Pair pair;CHECK(pair.start());
        CHECK(pair.session.set_state(entry.state)==Status::ok);
        ipc::SendLease send;ipc::RecvLease recv;
        CHECK(pair.producer.claim(send)==entry.send);
        CHECK(pair.consumer.peek(recv)==entry.recv);
    }
    Pair pair;CHECK(pair.start());
    ipc::SendLease send;
    CHECK(pair.producer.claim(send)==Status::ok);
    send.bytes()[0]=73;
    CHECK(send.stage(1)==Status::ok);
    CHECK(pair.session.set_state(ipc::State::stopping)==Status::ok);
    CHECK(pair.producer.flush()==Status::ok);
    CHECK(pair.session.set_state(ipc::State::draining)==Status::ok);
    std::array<std::uint8_t,1> output{};std::uint32_t length=0;
    CHECK(pair.consumer.try_recv(output,length)==Status::ok && output[0]==73);
    CHECK(pair.consumer.try_recv(output,length)==Status::end_of_stream);
    CHECK(pair.consumer.flush_release()==Status::ok && pair.producer.flush()==Status::ok);
    return true;
}

bool U9() {
    Pair pair;CHECK(pair.start());
    for(std::uint8_t i=0;i<3;++i) {
        ipc::SendLease send;CHECK(pair.producer.claim(send)==Status::ok);
        send.bytes()[0]=i;CHECK(send.stage(1)==Status::ok);
    }
    ipc::RecvLease unseen;
    CHECK(pair.consumer.peek(unseen)==Status::would_block && pair.session.tail()==0);
    CHECK(pair.producer.flush()==Status::ok);
    for(std::uint8_t i=0;i<3;++i) {
        std::array<std::uint8_t,1> output{};std::uint32_t length=0;
        CHECK(pair.consumer.try_recv(output,length)==Status::ok && output[0]==i);
    }
    Pair full;CHECK(full.start());
    for(std::uint8_t i=0;i<4;++i) {
        ipc::SendLease send;CHECK(full.producer.claim(send)==Status::ok);
        send.bytes()[0]=i;CHECK(send.stage(1)==Status::ok);
    }
    ipc::SendLease blocked;CHECK(full.producer.claim(blocked)==Status::would_block);
    CHECK(full.producer.flush()==Status::ok);
    for(unsigned i=0;i<2;++i) {
        ipc::RecvLease recv;CHECK(full.consumer.peek(recv)==Status::ok);
        CHECK(recv.defer()==Status::ok);
    }
    CHECK(full.session.head()==0 && full.producer.claim(blocked)==Status::would_block);
    CHECK(full.consumer.flush_release()==Status::ok && full.session.head()==2);
    const std::array<std::uint8_t,1> extra{9};
    CHECK(full.producer.try_send(extra)==Status::ok);
    return true;
}

bool U10() {
    using Slot=ipc::detail::SlotHeader;
    const std::array<void(*)(Slot&),4> mutations{
        +[](Slot& s){++s.sequence;},+[](Slot& s){s.length=0;},
        +[](Slot& s){s.length=65;},+[](Slot& s){s.reserved=1;}};
    for(const auto mutation:mutations) {
        Pair pair;CHECK(pair.start());
        const std::array<std::uint8_t,1> value{4};CHECK(pair.producer.try_send(value)==Status::ok);
        mutation(pair.slot());
        ipc::RecvLease recv;CHECK(pair.consumer.peek(recv)==Status::protocol_error);
    }
    {
        Pair pair;CHECK(pair.start());
        atomic(pair.header().tail).store(5);
        ipc::RecvLease recv;CHECK(pair.consumer.peek(recv)==Status::protocol_error);
    }
    {
        Pair pair;CHECK(pair.start());
        const std::array<std::uint8_t,1> value{4};CHECK(pair.producer.try_send(value)==Status::ok);
        ipc::RecvLease recv;CHECK(pair.consumer.peek(recv)==Status::ok && recv.defer()==Status::ok);
        atomic(pair.header().tail).store(0);
        CHECK(pair.consumer.peek(recv)==Status::protocol_error);
    }
    {
        Pair pair;CHECK(pair.start());
        atomic(pair.header().head).store(1);
        ipc::SendLease send;CHECK(pair.producer.claim(send)==Status::protocol_error);
    }
    {
        Pair pair;CHECK(pair.start(4,64,100));
        atomic(pair.header().head).store(95);
        ipc::SendLease send;CHECK(pair.producer.claim(send)==Status::protocol_error);
    }
    {
        Pair pair;CHECK(pair.start());
        ipc::SendLease send;CHECK(pair.producer.claim(send)==Status::ok && send.stage(1)==Status::ok);
        atomic(pair.header().head).store(1);
        CHECK(pair.producer.claim(send)==Status::protocol_error);
    }
    {
        Pair pair;CHECK(pair.start());
        pair.header().capacity=0;pair.header().max_payload=0;pair.header().slot_stride=0;
        pair.header().total_bytes=0;pair.header().notify_mode=99;
        const std::array<std::uint8_t,1> value{77};std::array<std::uint8_t,1> result{};
        std::uint32_t length=0;
        CHECK(pair.producer.try_send(value)==Status::ok);
        CHECK(pair.consumer.try_recv(result,length)==Status::ok && result==value);
    }
    return true;
}

std::uint64_t now_ns() {
    timespec now{};
    if(ipc::sys::clock_gettime(CLOCK_MONOTONIC,&now)!=0) return 0;
    return static_cast<std::uint64_t>(now.tv_sec)*1000000000U+static_cast<std::uint64_t>(now.tv_nsec);
}

bool U14_run(ipc::Notify mode,bool batch) {
    constexpr std::uint64_t messages=1000000;
    Pair pair;
    CHECK(ipc::Session::create({64,64,mode,0,0},pair.session)==Status::ok);
    // TSan 必須看見同一個虛擬位址；兩份 fd mmap 的實體頁相同仍不足以觀察 race。
    CHECK(ipc::Producer::open_memory(pair.session.data(),pair.session.size(),pair.session.generation(),{},pair.producer)==Status::ok);
    CHECK(ipc::Consumer::open_memory(pair.session.data(),pair.session.size(),pair.session.generation(),{},pair.consumer)==Status::ok);
    CHECK(pair.session.set_state(ipc::State::running)==Status::ok);
    std::atomic<bool> failed{false};
    const auto deadline=now_ns()+30000000000ULL;
    auto within_time=[&](std::uint64_t attempt) {
        if(failed.load(std::memory_order_relaxed)) return false;
        if((attempt&1023U)==0 && now_ns()>=deadline) {failed.store(true);return false;}
        return true;
    };
    std::thread writer([&] {
        std::uint64_t sequence=0,attempts=0;
        while(sequence<messages && within_time(++attempts)) {
            std::array<std::uint8_t,8> bytes{};ipc::test::put_le64(bytes,sequence);
            Status status;
            if(!batch) status=pair.producer.send_until(bytes,deadline);
            else {
                ipc::SendLease lease;status=pair.producer.claim(lease);
                if(status==Status::ok) {
                    std::copy(bytes.begin(),bytes.end(),lease.bytes().begin());
                    status=lease.stage(8);
                    if(status==Status::ok && pair.producer.staged_count()>=8) status=pair.producer.flush();
                }
            }
            if(status==Status::ok) ++sequence;
            else if(status==Status::would_block) {
                if(pair.producer.wait_writable(deadline)!=Status::ok) {failed.store(true);break;}
            } else {failed.store(true);break;}
        }
        if(sequence!=messages || pair.producer.flush()!=Status::ok) failed.store(true);
    });
    std::thread reader([&] {
        std::uint64_t sequence=0,attempts=0;
        while(sequence<messages && within_time(++attempts)) {
            std::array<std::uint8_t,8> bytes{};std::uint32_t length=0;
            Status status;
            if(!batch) status=pair.consumer.recv_until(bytes,length,deadline);
            else {
                ipc::RecvLease lease;status=pair.consumer.peek(lease);
                if(status==Status::ok) {
                    length=static_cast<std::uint32_t>(lease.bytes().size());
                    if(length!=bytes.size()) {failed.store(true);break;}
                    std::copy(lease.bytes().begin(),lease.bytes().end(),bytes.begin());
                    status=lease.defer();
                    if(status==Status::ok && pair.consumer.deferred_count()>=8) status=pair.consumer.flush_release();
                }
            }
            if(status==Status::ok) {
                if(length!=8 || ipc::test::get_le64(bytes)!=sequence) {failed.store(true);break;}
                ++sequence;
            } else if(status==Status::would_block) {
                if(pair.consumer.wait_readable(deadline)!=Status::ok) {failed.store(true);break;}
            } else {failed.store(true);break;}
        }
        if(sequence!=messages || pair.consumer.flush_release()!=Status::ok) failed.store(true);
    });
    writer.join();reader.join();
    CHECK(!failed.load());
    CHECK(pair.session.head()==messages && pair.session.tail()==messages);
    std::cout<<"PASS U14 mode="<<static_cast<unsigned>(mode)<<" batch="<<(batch?8:1)
        <<" count="<<messages<<" futex_waits="<<pair.producer.wait_stats().futex_waits
        <<"/"<<pair.consumer.wait_stats().futex_waits<<"\n";
    return true;
}
bool U13() {return ipc::test::corrupt_command(1,5000)==0;}
bool U14() {
    for(const auto mode:{ipc::Notify::poll,ipc::Notify::always,ipc::Notify::cond})
        if(!U14_run(mode,false) || !U14_run(mode,true)) return false;
    return true;
}
bool U16() {return ipc::test::vectors()==Status::ok;}
} // namespace

int main(int argc,char** argv) {
    if(argc!=2) {std::cerr<<"ERROR: expected one unit ID\n";return 1;}
    struct Test {std::string_view name;bool(*run)();};
    const std::array tests{Test{"U1",U1},Test{"U2",U2},Test{"U3",U3},Test{"U4",U4},
        Test{"U5",U5},Test{"U6",U6},Test{"U7",U7},Test{"U8",U8},Test{"U9",U9},
        Test{"U10",U10},Test{"U13",U13},Test{"U14",U14},Test{"U16",U16}};
    try {
        for(const auto& test:tests) if(test.name==argv[1]) {
            if(!test.run()) return 1;
            std::cout<<"PASS "<<test.name<<"\n";return 0;
        }
    } catch(const std::exception& error) {std::cerr<<"ERROR: "<<error.what()<<"\n";return 1;}
    std::cerr<<"ERROR: unknown unit ID\n";return 1;
}
