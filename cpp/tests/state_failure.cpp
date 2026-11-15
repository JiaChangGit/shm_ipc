#include "ipc.hpp"
#include "layout.hpp"
#include <cerrno>
#include <iostream>

namespace {unsigned attempts=0;}
// GNU linker 的 C++ symbol 包裝；只對此測試替換 L0，不依賴另一語言的 library。
extern "C" int __wrap__ZN3ipc3sys10futex_wakeEPji(std::uint32_t*,int) {
    ++attempts;
    if((attempts&1U)!=0) {errno=EIO;return -1;}
    errno=0;
    return 0;
}
#define CHECK(expression) do { if(!(expression)) { \
    std::cerr<<"FAIL state_failure line="<<__LINE__<<" "<<#expression<<"\n";return 1; } } while(false)
int main() {
    ipc::Session session;
    CHECK(ipc::Session::create({2,64,ipc::Notify::cond,0,0},session)==ipc::Status::ok);
    auto& header=*static_cast<ipc::detail::Header*>(session.data());
    CHECK(session.set_state(ipc::State::running)==ipc::Status::system_error);
    CHECK(attempts==2 && errno==EIO);
    CHECK(ipc::detail::atomic(header.lifecycle_state).load()==static_cast<std::uint32_t>(ipc::State::running));
    CHECK(ipc::detail::atomic(header.not_empty_epoch).load()==1 && ipc::detail::atomic(header.not_full_epoch).load()==1);
    CHECK(session.abort(7)==ipc::Status::system_error);
    CHECK(attempts==4 && errno==EIO);
    CHECK(ipc::detail::atomic(header.lifecycle_state).load()==static_cast<std::uint32_t>(ipc::State::aborted));
    CHECK(ipc::detail::atomic(header.abort_reason).load()==7);
    CHECK(ipc::detail::atomic(header.not_empty_epoch).load()==2 && ipc::detail::atomic(header.not_full_epoch).load()==2);
    std::cout<<"PASS state_failure status=SYSTEM_ERROR attempts=4 first_errno=EIO state=ABORTED reason=7\n";
    return 0;
}
