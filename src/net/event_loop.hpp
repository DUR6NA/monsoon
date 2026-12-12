// Single-threaded proactor event loop: IOCP on Windows, epoll on Linux.
//
// Threading rules
//  * run() executes on the calling thread (the "loop thread") until stop().
//  * stop() and post() are thread-safe. Everything else — timers, sockets,
//    resolver, listener — must be used from the loop thread (or before run()
//    starts / after it returns, but never concurrently with it).
//  * Every completion callback is invoked on the loop thread, never
//    re-entrantly from inside the call that started the operation.
//  * Objects bound to a loop (sockets, Resolver, HttpClient, ...) must be
//    destroyed before the loop. Destroying such an object guarantees that none
//    of its callbacks runs afterwards.
#pragma once

#include <functional>
#include <memory>

#include "base/types.hpp"
#include "net/stats.hpp"

namespace mn::net {

namespace detail {
class LoopCore;
}

class EventLoop {
public:
    EventLoop();
    ~EventLoop();
    EventLoop(const EventLoop&) = delete;
    EventLoop& operator=(const EventLoop&) = delete;

    // Runs on the calling thread until stop() is called.
    void run();
    // Runs until stop() or until `max` elapsed. Returns true if stop() ended it.
    bool run_for(Duration max);
    // Thread-safe; run() returns after the current iteration. A stop()
    // requested while the loop is not running makes the next run() return
    // immediately.
    void stop();
    // Thread-safe FIFO task queue; tasks run on the loop thread.
    void post(std::function<void()> fn);
    bool in_loop_thread() const;

    // One-shot timer. Returns an id for cancel_timer(). Loop thread only.
    u64 add_timer(Duration delay, std::function<void()> fn);
    // No-op if the timer already fired or was cancelled.
    void cancel_timer(u64 id);

    // Cached time, refreshed every loop iteration (cheap).
    TimePoint now() const;

    Stats stats() const;  // thread-safe snapshot

    detail::LoopCore& core() { return *core_; }  // internal

private:
    std::unique_ptr<detail::LoopCore> core_;
};

}  // namespace mn::net
