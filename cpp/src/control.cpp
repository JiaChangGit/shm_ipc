#include "runtime.hpp"
#include "system.hpp"
#include <array>
#include <cerrno>
#include <sys/socket.h>

namespace ipc::runtime {
bool send_frame(int fd,std::uint32_t type,std::uint32_t code,std::uint64_t arg) noexcept
{
    std::array<std::uint8_t,16> bytes{};
    for(unsigned i=0;i<4;++i) {
        bytes[i]=static_cast<std::uint8_t>(type>>(i*8U));
        bytes[i+4]=static_cast<std::uint8_t>(code>>(i*8U));
    }
    for(unsigned i=0;i<8;++i) bytes[i+8]=static_cast<std::uint8_t>(arg>>(i*8U));
    const auto count=sys::send(fd,bytes.data(),bytes.size(),MSG_NOSIGNAL);
    if(count==static_cast<ssize_t>(bytes.size())) return true;
    if(count>=0) errno=EPROTO;
    return false;
}
int recv_frame(int fd,Frame& frame,int flags) noexcept
{
    std::array<std::uint8_t,17> bytes{};
    const auto count=sys::recv(fd,bytes.data(),bytes.size(),flags|MSG_TRUNC);
    if(count<0) return -1;
    if(count==0) {
        pollfd peer{fd,POLLIN|POLLRDHUP,0};
        if(sys::poll(&peer,1,0)<0) return -1;
        if((peer.revents&(POLLHUP|POLLRDHUP))!=0) return 0;
        errno=EPROTO;
        return -1;
    }
    if(count!=16) {errno=EPROTO;return -1;}
    Frame value;
    for(unsigned i=0;i<4;++i) {
        value.type|=static_cast<std::uint32_t>(bytes[i])<<(i*8U);
        value.code|=static_cast<std::uint32_t>(bytes[i+4])<<(i*8U);
    }
    for(unsigned i=0;i<8;++i) value.arg|=static_cast<std::uint64_t>(bytes[i+8])<<(i*8U);
    frame=value;
    return 1;
}
std::uint64_t now_ns() noexcept
{
    timespec time{};
    if(sys::clock_gettime(CLOCK_MONOTONIC,&time)!=0) return 0;
    return static_cast<std::uint64_t>(time.tv_sec)*1000000000ULL+static_cast<std::uint64_t>(time.tv_nsec);
}
bool sleep_ns(std::uint64_t ns) noexcept
{
    const timespec time{static_cast<time_t>(ns/1000000000ULL),static_cast<long>(ns%1000000000ULL)};
    const int result=sys::clock_nanosleep(CLOCK_MONOTONIC,0,&time,nullptr);
    if(result!=0) errno=result;
    return result==0;
}
void json_string(std::FILE* output,std::string_view text) noexcept
{
    std::fputc('"',output);
    for(char raw:text) {
        const auto c=static_cast<unsigned char>(raw);
        if(c=='"' || c=='\\') {std::fputc('\\',output);std::fputc(c,output);}
        else if(c<32) std::fprintf(output,"\\u%04x",static_cast<unsigned>(c));
        else std::fputc(c,output);
    }
    std::fputc('"',output);
}
const char* status_name(Status status) noexcept
{
    static constexpr std::array names{"OK","WOULD_BLOCK","TIMEOUT","END_OF_STREAM","SHUTTING_DOWN",
        "INVALID_ARGUMENT","INVALID_STATE","ABI_MISMATCH","SESSION_ABORTED","PROTOCOL_ERROR","SYSTEM_ERROR","PEER_LOST"};
    const int n=static_cast<int>(status);
    return n>=0 && static_cast<std::size_t>(n)<names.size()?names[static_cast<std::size_t>(n)]:"UNKNOWN";
}
} // namespace ipc::runtime
