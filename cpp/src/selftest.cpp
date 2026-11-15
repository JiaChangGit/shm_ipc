#include "selftest.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cinttypes>
#include <cstdio>
#include <cstring>
#include <limits>

namespace ipc::test {
std::uint64_t mix(std::uint64_t value) noexcept
{
    value+=UINT64_C(0x9e3779b97f4a7c15);
    value=(value^(value>>30U))*UINT64_C(0xbf58476d1ce4e5b9);
    value=(value^(value>>27U))*UINT64_C(0x94d049bb133111eb);
    return value^(value>>31U);
}

void put_le64(std::span<std::uint8_t> output,std::uint64_t value) noexcept
{
    for(std::size_t i=0;i<std::min(output.size(),std::size_t{8});++i)
        output[i]=static_cast<std::uint8_t>(value>>(i*8U));
}

std::uint64_t get_le64(std::span<const std::uint8_t> input) noexcept
{
    std::uint64_t value=0;
    for(std::size_t i=0;i<std::min(input.size(),std::size_t{8});++i)
        value|=static_cast<std::uint64_t>(input[i])<<(i*8U);
    return value;
}

std::uint32_t pattern_length(std::uint64_t seed,std::uint64_t sequence,
                             std::uint32_t maximum,bool variable) noexcept
{
    if(maximum<payload_min || maximum>payload_max) return 0;
    if(!variable) return maximum;
    const auto base=mix(seed^mix(sequence));
    return 16U+static_cast<std::uint32_t>(mix(base^UINT64_C(0x5851f42d4c957f2d))%(maximum-15U));
}

std::uint32_t pattern_fill(std::span<std::uint8_t> output,std::uint64_t seed,
    std::uint64_t sequence,std::uint32_t maximum,bool variable,std::uint64_t timestamp) noexcept
{
    const auto length=pattern_length(seed,sequence,maximum,variable);
    if(length==0 || output.size()<length) return 0;
    put_le64(output.first(8),sequence);
    put_le64(output.subspan(8,8),timestamp);
    const auto base=mix(seed^mix(sequence));
    for(std::uint32_t offset=16,word=0;offset<length;offset+=8U,++word) {
        const auto bytes=std::min(8U,length-offset);
        put_le64(output.subspan(offset,bytes),mix(base+word));
    }
    return length;
}

std::uint64_t fnv1a(std::span<const std::uint8_t> input) noexcept
{
    auto value=UINT64_C(0xcbf29ce484222325);
    for(const auto byte:input) value=(value^byte)*UINT64_C(0x100000001b3);
    return value;
}

std::uint32_t histogram_index(std::uint64_t value) noexcept
{
    if(value<8) return static_cast<std::uint32_t>(value);
    const auto exponent=static_cast<unsigned>(std::bit_width(value)-1);
    return static_cast<std::uint32_t>((exponent-3U)*8U+8U+((value>>(exponent-3U))&7U));
}

std::uint64_t histogram_low(std::uint32_t index) noexcept
{
    if(index<8) return index;
    if(index>=496) return std::numeric_limits<std::uint64_t>::max();
    const auto exponent=(index-8U)/8U+3U;
    return static_cast<std::uint64_t>(8U+(index-8U)%8U)<<(exponent-3U);
}

Status vectors() noexcept
{
    struct Vector { std::uint64_t seed,sequence; std::uint32_t maximum; bool variable;
                    std::uint32_t length; std::uint64_t hash; };
    constexpr std::array values={
        Vector{1,0,64,false,64,UINT64_C(0x183dda66b882c1ec)},
        Vector{1,1,256,true,147,UINT64_C(0xd1955f24e0c6e02b)},
        Vector{42,UINT64_C(4294967295),4096,true,231,UINT64_C(0xc7045a8bfc0dbc63)},
        Vector{UINT64_C(3735928559),UINT64_C(123456789),4096,false,4096,UINT64_C(0x9610133b26af54fa)},
        Vector{7,65536,64,true,24,UINT64_C(0x370af37d4d8e73bb)}
    };
    std::array<std::uint8_t,payload_max> output{};
    for(const auto& vector:values) {
        const auto length=pattern_fill(output,vector.seed,vector.sequence,vector.maximum,vector.variable);
        if(length!=vector.length || fnv1a(std::span(output).first(length))!=vector.hash)
            return Status::protocol_error;
    }
    if(histogram_index(8)!=8 || histogram_index(15)!=15 || histogram_index(16)!=16
       || histogram_index(1000)!=63 || histogram_low(63)!=960
       || histogram_index(std::numeric_limits<std::uint64_t>::max())!=495)
        return Status::protocol_error;
    for(std::uint32_t index=0;index<496;++index) {
        const auto low=histogram_low(index);
        if(histogram_index(low)!=index) return Status::protocol_error;
        if(index+1U<496 && histogram_index(histogram_low(index+1U)-1U)!=index)
            return Status::protocol_error;
    }
    return Status::ok;
}

int pattern_command(std::uint64_t seed,std::uint64_t sequence,
                    std::uint32_t maximum,bool variable) noexcept
{
    std::array<std::uint8_t,payload_max> output{};
    const auto length=pattern_fill(output,seed,sequence,maximum,variable);
    if(length==0) { std::fputs("ERROR: invalid pattern configuration\n",stderr); return 1; }
    std::printf("len=%" PRIu32 " fnv=%016" PRIx64 "\n",length,fnv1a(std::span(output).first(length)));
    return 0;
}

namespace {
constexpr std::size_t image_bytes=header_bytes+8U*128U;
constexpr Generation generation={0x23,0x07,0x91,0x42,0x51,0xa6,0x8c,0x19,
                                 0xed,0x31,0x55,0x62,0xc0,0x88,0x4a,0x16};
template<class T> void atomic_store(std::uint8_t* base,std::size_t offset,T value) noexcept
{
    std::atomic_ref<T>(*reinterpret_cast<T*>(base+offset)).store(value,std::memory_order_relaxed);
}
bool legal(Status status) noexcept
{
    const auto number=static_cast<int>(status);
    return number>=static_cast<int>(Status::ok) && number<=static_cast<int>(Status::peer_lost);
}
void mutate(std::span<std::uint8_t> image,std::uint64_t& state) noexcept
{
    // 加重 ABI 與游標欄位的覆蓋率，其餘位置仍由 seed 決定。
    constexpr std::array<std::size_t,24> fields={0,8,12,16,32,36,40,44,48,56,64,128,
        132,136,256,384,512,576,640,704,768,832,4096,4104};
    state=mix(state);
    const auto count=1U+static_cast<unsigned>(state&7U);
    for(unsigned byte=0;byte<count;++byte) {
        state=mix(state);
        const auto position=(state&1U)==0
            ? fields[static_cast<std::size_t>((state>>8U)%fields.size())]+static_cast<std::size_t>((state>>24U)&3U)
            : static_cast<std::size_t>((state>>8U)%image.size());
        state=mix(state);
        image[position]=static_cast<std::uint8_t>(state>>32U);
    }
}
struct alignas(64) GuardedImage {
    std::array<std::uint8_t,64> before{};
    alignas(64) std::array<std::uint8_t,image_bytes> image{};
    std::array<std::uint8_t,64> after{};
};
struct GuardedBuffer {
    std::array<std::uint8_t,32> before{};
    std::array<std::uint8_t,64> bytes{};
    std::array<std::uint8_t,32> after{};
};
template<std::size_t N> bool intact(const std::array<std::uint8_t,N>& bytes) noexcept
{
    return std::all_of(bytes.begin(),bytes.end(),[](auto value){return value==0xa5;});
}
} // namespace

int corrupt_command(std::uint64_t seed,std::uint64_t iterations) noexcept
{
    if(iterations==0) { std::fputs("ERROR: corrupt iterations must be positive\n",stderr); return 1; }
    alignas(64) std::array<std::uint8_t,image_bytes> original{};
    const Config config{8,64,Notify::poll,0,0};
    if(initialize_memory(original.data(),original.size(),config,generation)!=Status::ok) return 4;
    for(std::uint64_t position=0;position<5;++position) {
        const auto slot=header_bytes+static_cast<std::size_t>(position)*128U;
        atomic_store(original.data(),slot,position);
        atomic_store(original.data(),slot+8U,std::uint32_t{8});
        atomic_store(original.data(),slot+12U,std::uint32_t{0});
        put_le64(std::span(original).subspan(slot+16U,8),position);
    }
    atomic_store(original.data(),0x180U,std::uint64_t{5});
    std::uint64_t state=seed,rejected=0,receives=0,sends=0;
    for(std::uint64_t iteration=0;iteration<iterations;++iteration) {
        GuardedImage storage;
        storage.before.fill(0xa5); storage.after.fill(0xa5);
        std::memcpy(storage.image.data(),original.data(),image_bytes);
        GuardedBuffer buffer;
        buffer.before.fill(0xa5); buffer.after.fill(0xa5);
        const bool after_attach=(iteration&1U)!=0;
        if(!after_attach) mutate(storage.image,state);
        Producer producer;
        Consumer consumer;
        const auto producer_status=Producer::open_memory(storage.image.data(),image_bytes,generation,{},producer);
        const auto consumer_status=Consumer::open_memory(storage.image.data(),image_bytes,generation,{},consumer);
        if(!legal(producer_status) || !legal(consumer_status)) {
            std::fprintf(stderr,"FAIL corrupt iteration=%" PRIu64 " stage=attach_status\n",iteration); return 3;
        }
        rejected+=(producer_status!=Status::ok ? 1U:0U)+(consumer_status!=Status::ok ? 1U:0U);
        atomic_store(storage.image.data(),0x80U,static_cast<std::uint32_t>(State::running));
        if(after_attach) mutate(storage.image,state);
        for(unsigned operation=0;operation<32;++operation) {
            std::uint32_t length=0;
            const auto received=consumer.try_recv(buffer.bytes,length);
            ++receives;
            const std::array<std::uint8_t,8> outgoing={1,2,3,4,5,6,7,8};
            const auto sent=producer.try_send(outgoing);
            ++sends;
            if(!legal(received) || !legal(sent) || length>buffer.bytes.size()
               || !intact(buffer.before) || !intact(buffer.after)
               || !intact(storage.before) || !intact(storage.after)) {
                std::fprintf(stderr,"FAIL corrupt iteration=%" PRIu64 " operation=%u\n",iteration,operation);
                return 3;
            }
        }
    }
    std::printf("PASS corrupt seed=%" PRIu64 " iters=%" PRIu64 " recv_calls=%" PRIu64
                " send_calls=%" PRIu64 " attach_rejections=%" PRIu64 "\n",
                seed,iterations,receives,sends,rejected);
    return 0;
}
} // namespace ipc::test
