#include "runtime.hpp"
#include "system.hpp"
#include <array>
#include <cerrno>
#include <iostream>
#include <sys/socket.h>

#define CHECK(expression) do { if(!(expression)) { \
    std::cerr<<"FAIL control line="<<__LINE__<<" "<<#expression<<" errno="<<errno<<"\n";return 1; } } while(false)

int main() {
    int sockets[2]{-1,-1};
    CHECK(ipc::sys::socketpair(AF_UNIX,SOCK_SEQPACKET|SOCK_CLOEXEC,0,sockets)==0);
    ipc::UniqueFd left{sockets[0]},right{sockets[1]};
    constexpr std::array<std::uint8_t,16> expected{0x44,0x33,0x22,0x11,0xdd,0xcc,0xbb,0xaa,
        0x08,0x07,0x06,0x05,0x04,0x03,0x02,0x01};
    CHECK(ipc::runtime::send_frame(left.get(),0x11223344U,0xaabbccddU,0x0102030405060708ULL));
    std::array<std::uint8_t,16> bytes{};
    CHECK(ipc::sys::recv(right.get(),bytes.data(),bytes.size(),MSG_TRUNC)==16 && bytes==expected);
    CHECK(ipc::sys::send(left.get(),expected.data(),expected.size(),MSG_NOSIGNAL)==16);
    ipc::runtime::Frame decoded{};
    CHECK(ipc::runtime::recv_frame(right.get(),decoded)==1);
    CHECK(decoded.type==0x11223344U && decoded.code==0xaabbccddU && decoded.arg==0x0102030405060708ULL);
    std::array<std::uint8_t,100> malformed{};malformed.fill(0xa5);
    for(const auto length:std::array<std::size_t,4>{0,1,17,100}) {
        CHECK(ipc::sys::send(left.get(),malformed.data(),length,MSG_NOSIGNAL)==static_cast<ssize_t>(length));
        decoded={7,8,9};errno=0;
        CHECK(ipc::runtime::recv_frame(right.get(),decoded)==-1 && errno==EPROTO);
        CHECK(decoded.type==7 && decoded.code==8 && decoded.arg==9);
    }
    errno=0;
    CHECK(ipc::runtime::recv_frame(right.get(),decoded,MSG_DONTWAIT)==-1);
    CHECK(errno==EAGAIN || errno==EWOULDBLOCK);
    left.reset();
    CHECK(ipc::runtime::recv_frame(right.get(),decoded)==0);
    errno=0;
    CHECK(!ipc::runtime::send_frame(right.get(),ipc::runtime::start,0,0));
    CHECK(errno==EPIPE || errno==ECONNRESET);
    std::cout<<"PASS control endian=LE16 invalid_lengths=0,1,17,100 eof=OK msg_nosignal=OK\n";
    return 0;
}
