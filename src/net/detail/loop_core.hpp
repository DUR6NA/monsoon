// Internal: the event loop's machinery, shared by the socket implementations.
#pragma once

#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>

#include "net/detail/platform.hpp"
#include "net/stats.hpp"

namespace mn::net {
class EventLoop;
class Resolver;
}  // namespace mn::net

namespace mn::net::detail {

class IoObject;

#ifdef _WIN32
// One overlapped operation. The OVERLAPPED is wrapped in a standard-layout
// struct so the completion can be mapped back to its op.
struct IocpOp {
    struct Wrap {
        OVERLAPPED ov;
        IocpOp* op;
    } w{};
    // Non-null while the kernel owns the op: keeps the owning object (and so
    // the OVERLAPPED and any buffers it references) alive until completion.
    std::shared_ptr<IoObject> keep;

    IocpOp() { w.op = this; }
    IocpOp(const IocpOp&) = delete;
    IocpOp& operator=(const IocpOp&) = delete;
    bool in_flight() const { return keep != nullptr; }
    OVERLAPPED* ov() { return &w.ov; }
};
#endif

// Base for everything the loop dispatches to. Always owned by a shared_ptr.
class IoObject : public std::enable_shared_from_this<IoObject> {
public:
    virtual ~IoObject() = default;
    // Runs from the loop's ready queue after schedule().
    virtual void on_scheduled() = 0;
#ifdef _WIN32
    // An overlapped op completed. `ok` is NT_SUCCESS of the op's status; use
    // op_error() to fetch the Winsock error when it is false.
    virtual void on_complete(IocpOp& op, DWORD bytes, bool ok) = 0;
#else
    // epoll readiness (EPOLLIN/EPOLLOUT/...).
    virtual void on_events(u32 events) = 0;
#endif
    bool scheduled_ = false;
};

#ifdef _WIN32
// Winsock error of a completed op on socket `s` (0 when it succeeded).
int op_error(socket_t s, IocpOp& op);
#endif

struct Counters {
    std::atomic<u64> tcp_open{0}, listeners_open{0}, udp_open{0};
    std::atomic<u64> tcp_connect_attempts{0}, tcp_connect_ok{0}, tcp_connect_fail{0};
    std::array<std::atomic<u64>, kErrcCount> tcp_connect_fail_by{};
    std::atomic<u64> tcp_accepted{0}, tcp_accept_errors{0};
    std::atomic<u64> tcp_bytes_in{0}, tcp_bytes_out{0}, tcp_read_errors{0}, tcp_write_errors{0};
    std::atomic<u64> udp_bytes_in{0}, udp_bytes_out{0}, udp_dgrams_in{0}, udp_dgrams_out{0};
    std::atomic<u64> udp_send_drops{0}, udp_send_errors{0}, udp_recv_errors{0}, udp_truncated{0};
    std::atomic<u64> dns_lookups{0}, dns_cache_hits{0}, dns_failures{0};
    std::atomic<u64> proxy_failures{0};
    std::atomic<u64> http_requests{0}, http_failures{0}, http_status_errors{0}, http_bytes_in{0},
        http_bytes_out{0}, http_reused{0}, tls_handshakes{0}, tls_failures{0};
    std::atomic<u64> iterations{0}, busy_us{0}, idle_us{0}, timers_active{0}, posted{0};

    static void add(std::atomic<u64>& c, u64 v = 1) { c.fetch_add(v, std::memory_order_relaxed); }
    static void sub(std::atomic<u64>& c, u64 v = 1) { c.fetch_sub(v, std::memory_order_relaxed); }
};

// Lets other threads post to a loop that may already be gone.
struct LoopHandle {
    std::mutex mu;
    class LoopCore* core = nullptr;  // null once the loop is destroyed
    bool post(std::function<void()> fn);
};

class LoopCore {
public:
    explicit LoopCore(EventLoop& owner);
    ~LoopCore();
    LoopCore(const LoopCore&) = delete;
    LoopCore& operator=(const LoopCore&) = delete;

    EventLoop& owner;
    Counters ctr;
    std::shared_ptr<LoopHandle> handle = std::make_shared<LoopHandle>();

    // --- any thread
    void post(std::function<void()> fn);
    void request_stop();
    bool in_loop_thread() const { return std::this_thread::get_id() == loop_thread_.load(); }

    // --- loop thread
    void run();
    bool run_for(Duration max);
    TimePoint now() const { return now_; }
    void schedule(IoObject& obj);
    u64 add_timer(Duration delay, std::function<void()> fn);
    void cancel_timer(u64 id);
    Resolver& internal_resolver();
    // Called by ~EventLoop before the core is destroyed.
    void shutdown_internal();

#ifdef _WIN32
    HANDLE iocp() const { return iocp_; }
    Error associate(socket_t s);
    // Call right before issuing an overlapped op; undo with op_failed() if the
    // call fails synchronously (then no completion will be queued).
    void op_issued(IocpOp& op, IoObject& obj);
    void op_failed(IocpOp& op);
#else
    int epfd() const { return epfd_; }
    Error add_fd(int fd, IoObject& obj, u32 events);
    void del_fd(int fd);
    // Keeps `obj` alive until the current dispatch batch has finished (an
    // epoll batch may still hold raw pointers to it).
    void retire(IoObject& obj);
#endif

private:
    void iteration(bool may_block, TimePoint until);
    void run_timers();
    void run_posted();
    void run_ready();
    void wait_and_dispatch(int timeout_ms);  // platform
    void wake();                             // platform
    void platform_init();
    void platform_shutdown();

    std::atomic<std::thread::id> loop_thread_;
    std::atomic<bool> stop_{false};
    TimePoint now_;

    // posted tasks
    std::mutex post_mu_;
    std::vector<std::function<void()>> posted_;
    std::vector<std::function<void()>> posted_run_;
    std::atomic<bool> wake_pending_{false};

    // ready queue
    std::vector<std::shared_ptr<IoObject>> ready_;
    std::vector<std::shared_ptr<IoObject>> ready_run_;

    // timers: min-heap on (deadline, id) with lazy deletion
    struct TimerEntry {
        TimePoint deadline;
        u64 id;
    };
    std::vector<TimerEntry> heap_;
    std::unordered_map<u64, std::function<void()>> timers_;
    u64 next_timer_id_ = 1;

    std::unique_ptr<Resolver> resolver_;

#ifdef _WIN32
    HANDLE iocp_ = nullptr;
    size_t in_flight_ = 0;
#else
    int epfd_ = -1;
    int evfd_ = -1;
    std::vector<std::shared_ptr<IoObject>> graveyard_;
#endif
};

}  // namespace mn::net::detail
