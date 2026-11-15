#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>

namespace ipc {
enum class Status : int {
    ok=0, would_block=1, timeout=2, end_of_stream=3, shutting_down=4,
    invalid_argument=5, invalid_state=6, abi_mismatch=7, session_aborted=8,
    protocol_error=9, system_error=10, peer_lost=11
};
enum class Role : std::uint32_t { producer=1, consumer=2 };
enum class Notify : std::uint32_t { poll=0, always=1, cond=2 };
enum class State : std::uint32_t { init=0, ready=1, running=2, stopping=3,
                                 draining=4, stopped=5, aborted=6 };
using Generation=std::array<std::uint8_t,16>;
inline constexpr std::size_t header_bytes=4096;
inline constexpr std::uint32_t payload_min=64, payload_max=4096;
struct Config {
    std::uint32_t capacity=1024, max_payload=256;
    Notify notify=Notify::always;
    std::uint32_t flags=0;
    std::uint64_t initial_position=0;
};
struct WaitOptions {
    std::uint32_t spin_limit=0, wait_slice_ms=50;
    bool spin_auto=false;
    int control_fd=-1;
    std::uint32_t pre_wait_sleep_ms=0;
    bool chaos_enabled=false;
    std::uint64_t chaos_seed=0;
};
struct WaitStats {
    std::uint64_t spins=0, flushes=0, futex_waits=0, futex_wakes=0, futex_eagain=0;
    std::uint64_t futex_eintr=0, slice_timeouts=0, late_ready=0, op_timeouts=0;
    std::uint32_t spin_limit_final=0;
    bool woke_from_futex=false;
};

class UniqueFd {
    int fd_=-1;
public:
    UniqueFd() noexcept=default;
    explicit UniqueFd(int fd) noexcept : fd_(fd) {}
    ~UniqueFd();
    UniqueFd(const UniqueFd&)=delete;
    UniqueFd& operator=(const UniqueFd&)=delete;
    UniqueFd(UniqueFd&&) noexcept;
    UniqueFd& operator=(UniqueFd&&) noexcept;
    [[nodiscard]] int get() const noexcept { return fd_; }
    [[nodiscard]] int release() noexcept;
    void reset(int fd=-1) noexcept;
};

class Mapping {
    void* base_=nullptr;
    std::size_t size_=0;
    bool owns_=false;
public:
    Mapping() noexcept=default;
    Mapping(void* base,std::size_t size,bool owns) noexcept : base_(base),size_(size),owns_(owns) {}
    ~Mapping();
    Mapping(const Mapping&)=delete;
    Mapping& operator=(const Mapping&)=delete;
    Mapping(Mapping&&) noexcept;
    Mapping& operator=(Mapping&&) noexcept;
    void reset() noexcept;
    [[nodiscard]] void* data() const noexcept { return base_; }
    [[nodiscard]] std::size_t size() const noexcept { return size_; }
};

[[nodiscard]] Status layout_size(const Config&,std::uint32_t& stride,std::size_t& size) noexcept;
// initialize_memory 需獨占、64-byte 對齊且大小精確的 buffer；借用 region 不延長其生命週期。
[[nodiscard]] Status initialize_memory(void*,std::size_t,const Config&,const Generation&) noexcept;

class Region {
    Mapping mapping_;
    Config config_;
    std::uint32_t stride_=0;
    Generation generation_{};
public:
    Region() noexcept=default;
    ~Region()=default;
    Region(const Region&)=delete;
    Region& operator=(const Region&)=delete;
    Region(Region&&) noexcept=default;
    Region& operator=(Region&&) noexcept=default;
    [[nodiscard]] static Status open_fd(int,const Generation&,Region&) noexcept;
    [[nodiscard]] static Status open_memory(void*,std::size_t,const Generation&,Region&) noexcept;
    [[nodiscard]] void* data() const noexcept { return mapping_.data(); }
    [[nodiscard]] std::size_t size() const noexcept { return mapping_.size(); }
    [[nodiscard]] const Config& config() const noexcept { return config_; }
    [[nodiscard]] std::uint32_t stride() const noexcept { return stride_; }
};

class Session {
    UniqueFd fd_;
    Mapping mapping_;
    Generation generation_{};
public:
    Session() noexcept=default;
    ~Session()=default;
    Session(const Session&)=delete;
    Session& operator=(const Session&)=delete;
    Session(Session&&) noexcept=default;
    Session& operator=(Session&&) noexcept=default;
    [[nodiscard]] static Status create(const Config&,Session&) noexcept;
    [[nodiscard]] int memfd() const noexcept { return fd_.get(); }
    [[nodiscard]] void* data() const noexcept { return mapping_.data(); }
    [[nodiscard]] std::size_t size() const noexcept { return mapping_.size(); }
    [[nodiscard]] const Generation& generation() const noexcept { return generation_; }
    [[nodiscard]] Status set_state(State) noexcept;
    [[nodiscard]] Status abort(std::uint32_t reason) noexcept;
    void set_bench_phase(std::uint32_t) noexcept;
    void set_epochs(std::uint32_t) noexcept;
    [[nodiscard]] std::uint64_t head() const noexcept;
    [[nodiscard]] std::uint64_t tail() const noexcept;
};

namespace detail { struct Endpoint; struct RuntimeAccess; }
class Producer;
class Consumer;

// Lease 借用 endpoint；不得在 lease 有效時摧毀或取代其 owner 的 endpoint。
// owner move-construct 不改變內部 endpoint 位址；move-assign 的舊資源則會失效。
// bytes() 指向對端也能改寫的共享區；解析不可信內容前須複製到自己的 buffer。
class SendLease {
    detail::Endpoint* endpoint_=nullptr;
    std::uint8_t* payload_=nullptr;
    friend class Producer;
public:
    SendLease() noexcept=default;
    ~SendLease();
    SendLease(const SendLease&)=delete;
    SendLease& operator=(const SendLease&)=delete;
    SendLease(SendLease&&) noexcept;
    SendLease& operator=(SendLease&&) noexcept;
    [[nodiscard]] std::span<std::uint8_t> bytes() const noexcept;
    [[nodiscard]] Status stage(std::uint32_t length) noexcept;
    [[nodiscard]] Status commit(std::uint32_t length) noexcept;
    void cancel() noexcept;
    [[nodiscard]] explicit operator bool() const noexcept { return endpoint_!=nullptr; }
};

class RecvLease {
    detail::Endpoint* endpoint_=nullptr;
    const std::uint8_t* payload_=nullptr;
    std::uint32_t length_=0;
    friend class Consumer;
public:
    RecvLease() noexcept=default;
    ~RecvLease();
    RecvLease(const RecvLease&)=delete;
    RecvLease& operator=(const RecvLease&)=delete;
    RecvLease(RecvLease&&) noexcept;
    RecvLease& operator=(RecvLease&&) noexcept;
    [[nodiscard]] std::span<const std::uint8_t> bytes() const noexcept { return {payload_,length_}; }
    [[nodiscard]] Status defer() noexcept;
    [[nodiscard]] Status release() noexcept;
    void unpeek() noexcept;
    [[nodiscard]] explicit operator bool() const noexcept { return endpoint_!=nullptr; }
};

class Producer {
    std::unique_ptr<detail::Endpoint> endpoint_;
    friend struct detail::RuntimeAccess;
public:
    Producer() noexcept;
    ~Producer();
    Producer(const Producer&)=delete;
    Producer& operator=(const Producer&)=delete;
    Producer(Producer&&) noexcept;
    Producer& operator=(Producer&&) noexcept;
    [[nodiscard]] static Status open_fd(int,const Generation&,const WaitOptions&,Producer&) noexcept;
    [[nodiscard]] static Status open_memory(void*,std::size_t,const Generation&,const WaitOptions&,Producer&) noexcept;
    [[nodiscard]] Status claim(SendLease&) noexcept;
    [[nodiscard]] Status flush() noexcept;
    [[nodiscard]] Status try_send(std::span<const std::uint8_t>) noexcept;
    [[nodiscard]] Status wait_writable(std::uint64_t deadline_ns) noexcept;
    [[nodiscard]] Status send_until(std::span<const std::uint8_t>,std::uint64_t deadline_ns) noexcept;
    [[nodiscard]] WaitStats wait_stats() const noexcept;
    [[nodiscard]] std::uint64_t would_block() const noexcept;
    [[nodiscard]] std::uint32_t staged_count() const noexcept;
    [[nodiscard]] std::uint32_t bench_phase() const noexcept;
    [[nodiscard]] const Config& config() const noexcept;
};

class Consumer {
    std::unique_ptr<detail::Endpoint> endpoint_;
    friend struct detail::RuntimeAccess;
public:
    Consumer() noexcept;
    ~Consumer();
    Consumer(const Consumer&)=delete;
    Consumer& operator=(const Consumer&)=delete;
    Consumer(Consumer&&) noexcept;
    Consumer& operator=(Consumer&&) noexcept;
    [[nodiscard]] static Status open_fd(int,const Generation&,const WaitOptions&,Consumer&) noexcept;
    [[nodiscard]] static Status open_memory(void*,std::size_t,const Generation&,const WaitOptions&,Consumer&) noexcept;
    [[nodiscard]] Status peek(RecvLease&) noexcept;
    [[nodiscard]] Status flush_release() noexcept;
    [[nodiscard]] Status try_recv(std::span<std::uint8_t>,std::uint32_t& length) noexcept;
    [[nodiscard]] Status wait_readable(std::uint64_t deadline_ns) noexcept;
    [[nodiscard]] Status recv_until(std::span<std::uint8_t>,std::uint32_t& length,std::uint64_t deadline_ns) noexcept;
    [[nodiscard]] WaitStats wait_stats() const noexcept;
    [[nodiscard]] bool take_wait_wake() noexcept;
    [[nodiscard]] std::uint64_t would_block() const noexcept;
    [[nodiscard]] std::uint32_t deferred_count() const noexcept;
    [[nodiscard]] std::uint32_t bench_phase() const noexcept;
    [[nodiscard]] const Config& config() const noexcept;
};
} // namespace ipc
