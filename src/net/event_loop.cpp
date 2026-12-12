#include "net/event_loop.hpp"

#include <algorithm>
#include <climits>

#include "base/log.hpp"
#include "net/detail/loop_core.hpp"
#include "net/resolver.hpp"

namespace mn::net {

// ---------------------------------------------------------------------------
// EventLoop facade

EventLoop::EventLoop() : core_(std::make_unique<detail::LoopCore>(*this)) {}
EventLoop::~EventLoop() {
    core_->shutdown_internal();
    core_.reset();
}

void EventLoop::run() { core_->run(); }
bool EventLoop::run_for(Duration max) { return core_->run_for(max); }
void EventLoop::stop() { core_->request_stop(); }
void EventLoop::post(std::function<void()> fn) { core_->post(std::move(fn)); }
bool EventLoop::in_loop_thread() const { return core_->in_loop_thread(); }
u64 EventLoop::add_timer(Duration delay, std::function<void()> fn) { return core_->add_timer(delay, std::move(fn)); }
void EventLoop::cancel_timer(u64 id) { core_->cancel_timer(id); }
TimePoint EventLoop::now() const { return core_->now(); }

Stats EventLoop::stats() const {
    const auto& c = core_->ctr;
    auto ld = [](const std::atomic<u64>& a) { return a.load(std::memory_order_relaxed); };
    Stats s;
    s.tcp_sockets_open = ld(c.tcp_open);
    s.tcp_listeners_open = ld(c.listeners_open);
    s.udp_sockets_open = ld(c.udp_open);
    s.tcp_connect_attempts = ld(c.tcp_connect_attempts);
    s.tcp_connect_successes = ld(c.tcp_connect_ok);
    s.tcp_connect_failures = ld(c.tcp_connect_fail);
    for (size_t i = 0; i < kErrcCount; ++i) s.tcp_connect_failures_by_errc[i] = ld(c.tcp_connect_fail_by[i]);
    s.tcp_accepted = ld(c.tcp_accepted);
    s.tcp_accept_errors = ld(c.tcp_accept_errors);
    s.tcp_bytes_in = ld(c.tcp_bytes_in);
    s.tcp_bytes_out = ld(c.tcp_bytes_out);
    s.tcp_read_errors = ld(c.tcp_read_errors);
    s.tcp_write_errors = ld(c.tcp_write_errors);
    s.udp_bytes_in = ld(c.udp_bytes_in);
    s.udp_bytes_out = ld(c.udp_bytes_out);
    s.udp_datagrams_in = ld(c.udp_dgrams_in);
    s.udp_datagrams_out = ld(c.udp_dgrams_out);
    s.udp_send_drops = ld(c.udp_send_drops);
    s.udp_send_errors = ld(c.udp_send_errors);
    s.udp_receive_errors = ld(c.udp_recv_errors);
    s.udp_truncated = ld(c.udp_truncated);
    s.dns_lookups = ld(c.dns_lookups);
    s.dns_cache_hits = ld(c.dns_cache_hits);
    s.dns_failures = ld(c.dns_failures);
    s.proxy_handshake_failures = ld(c.proxy_failures);
    s.http_requests = ld(c.http_requests);
    s.http_failures = ld(c.http_failures);
    s.http_status_errors = ld(c.http_status_errors);
    s.http_bytes_in = ld(c.http_bytes_in);
    s.http_bytes_out = ld(c.http_bytes_out);
    s.http_connections_reused = ld(c.http_reused);
    s.tls_handshakes = ld(c.tls_handshakes);
    s.tls_failures = ld(c.tls_failures);
    s.loop_iterations = ld(c.iterations);
    s.loop_busy_us = ld(c.busy_us);
    s.loop_idle_us = ld(c.idle_us);
    s.timers_active = ld(c.timers_active);
    s.tasks_posted = ld(c.posted);
    return s;
}

namespace detail {

bool LoopHandle::post(std::function<void()> fn) {
    std::lock_guard lk(mu);
    if (!core) return false;
    core->post(std::move(fn));
    return true;
}

// ---------------------------------------------------------------------------
// LoopCore: common parts (timers, posted tasks, ready queue, run loop)

LoopCore::LoopCore(EventLoop& o) : owner(o) {
    ensure_net_init();
    loop_thread_.store(std::this_thread::get_id());
    now_ = Clock::now();
    platform_init();
    handle->core = this;
}

LoopCore::~LoopCore() {
    {
        std::lock_guard lk(handle->mu);
        handle->core = nullptr;
    }
    resolver_.reset();
    // Destroying queued work may release the last references to sockets.
    {
        std::vector<std::function<void()>> drop;
        {
            std::lock_guard lk(post_mu_);
            drop.swap(posted_);
        }
    }
    timers_.clear();
    heap_.clear();
    for (auto& o : ready_) o->scheduled_ = false;
    ready_.clear();
    platform_shutdown();
}

void LoopCore::post(std::function<void()> fn) {
    {
        std::lock_guard lk(post_mu_);
        posted_.push_back(std::move(fn));
    }
    Counters::add(ctr.posted);
    if (!wake_pending_.exchange(true, std::memory_order_acq_rel)) wake();
}

void LoopCore::request_stop() {
    stop_.store(true, std::memory_order_release);
    wake();
}

void LoopCore::schedule(IoObject& obj) {
    if (obj.scheduled_) return;
    obj.scheduled_ = true;
    ready_.push_back(obj.shared_from_this());
}

u64 LoopCore::add_timer(Duration delay, std::function<void()> fn) {
    u64 id = next_timer_id_++;
    if (delay < Duration::zero()) delay = Duration::zero();
    TimePoint deadline = Clock::now() + delay;
    timers_.emplace(id, std::move(fn));
    heap_.push_back(TimerEntry{deadline, id});
    std::push_heap(heap_.begin(), heap_.end(), [](const TimerEntry& a, const TimerEntry& b) {
        return a.deadline != b.deadline ? a.deadline > b.deadline : a.id > b.id;
    });
    ctr.timers_active.store(timers_.size(), std::memory_order_relaxed);
    return id;
}

void LoopCore::cancel_timer(u64 id) {
    if (timers_.erase(id) == 0) return;
    ctr.timers_active.store(timers_.size(), std::memory_order_relaxed);
    // Lazy deletion; compact when cancelled entries dominate the heap.
    if (heap_.size() > 64 && heap_.size() > 2 * timers_.size()) {
        std::erase_if(heap_, [this](const TimerEntry& e) { return !timers_.contains(e.id); });
        std::make_heap(heap_.begin(), heap_.end(), [](const TimerEntry& a, const TimerEntry& b) {
            return a.deadline != b.deadline ? a.deadline > b.deadline : a.id > b.id;
        });
    }
}

void LoopCore::run_timers() {
    auto cmp = [](const TimerEntry& a, const TimerEntry& b) {
        return a.deadline != b.deadline ? a.deadline > b.deadline : a.id > b.id;
    };
    // Timers added by callbacks during this pass wait for the next iteration,
    // so a zero-delay timer that re-arms itself cannot starve the loop.
    const u64 limit = next_timer_id_;
    while (!heap_.empty() && heap_.front().deadline <= now_) {
        TimerEntry top = heap_.front();
        if (top.id >= limit) break;
        std::pop_heap(heap_.begin(), heap_.end(), cmp);
        heap_.pop_back();
        auto it = timers_.find(top.id);
        if (it == timers_.end()) continue;  // cancelled
        auto fn = std::move(it->second);
        timers_.erase(it);
        ctr.timers_active.store(timers_.size(), std::memory_order_relaxed);
        if (fn) fn();
        if (stop_.load(std::memory_order_relaxed)) break;
    }
}

void LoopCore::run_posted() {
    wake_pending_.store(false, std::memory_order_release);
    {
        std::lock_guard lk(post_mu_);
        posted_run_.swap(posted_);
    }
    for (auto& fn : posted_run_) {
        if (fn) fn();
    }
    posted_run_.clear();
}

void LoopCore::run_ready() {
    // A few rounds per iteration: a read callback that immediately issues the
    // next read is served without another trip through the OS wait, while a
    // bounded round count keeps timers and I/O events from being starved.
    for (int round = 0; round < 8 && !ready_.empty(); ++round) {
        ready_run_.swap(ready_);
        for (auto& obj : ready_run_) {
            obj->scheduled_ = false;
            obj->on_scheduled();
        }
        ready_run_.clear();
        if (stop_.load(std::memory_order_relaxed)) break;
    }
}

void LoopCore::iteration(bool may_block, TimePoint until) {
    now_ = Clock::now();
    Counters::add(ctr.iterations);
    run_timers();
    run_posted();
    run_ready();
    if (stop_.load(std::memory_order_acquire)) return;

    int timeout_ms = 0;
    bool pending_work = !ready_.empty();
    if (!pending_work) {
        std::lock_guard lk(post_mu_);
        pending_work = !posted_.empty();
    }
    if (may_block && !pending_work) {
        // Drop cancelled timers sitting at the top so they don't cause wakeups.
        auto cmp = [](const TimerEntry& a, const TimerEntry& b) {
            return a.deadline != b.deadline ? a.deadline > b.deadline : a.id > b.id;
        };
        while (!heap_.empty() && !timers_.contains(heap_.front().id)) {
            std::pop_heap(heap_.begin(), heap_.end(), cmp);
            heap_.pop_back();
        }
        TimePoint wake_at = until;
        if (!heap_.empty() && heap_.front().deadline < wake_at) wake_at = heap_.front().deadline;
        if (wake_at == TimePoint::max()) {
            timeout_ms = -1;
        } else {
            auto t = Clock::now();
            if (wake_at <= t) {
                timeout_ms = 0;
            } else {
                // Round up so timers never fire early.
                auto us = std::chrono::duration_cast<Micros>(wake_at - t).count();
                i64 ms = (us + 999) / 1000;
                timeout_ms = static_cast<int>(std::min<i64>(ms, INT_MAX - 1));
            }
        }
    }
    wait_and_dispatch(timeout_ms);
}

void LoopCore::run() {
    loop_thread_.store(std::this_thread::get_id());
    auto t0 = Clock::now();
    u64 idle_before = ctr.idle_us.load(std::memory_order_relaxed);
    while (!stop_.load(std::memory_order_acquire)) iteration(true, TimePoint::max());
    stop_.store(false, std::memory_order_release);
    auto total = std::chrono::duration_cast<Micros>(Clock::now() - t0).count();
    u64 idle = ctr.idle_us.load(std::memory_order_relaxed) - idle_before;
    if (static_cast<u64>(total) > idle) Counters::add(ctr.busy_us, static_cast<u64>(total) - idle);
}

bool LoopCore::run_for(Duration max) {
    loop_thread_.store(std::this_thread::get_id());
    auto t0 = Clock::now();
    TimePoint until = t0 + max;
    u64 idle_before = ctr.idle_us.load(std::memory_order_relaxed);
    bool stopped = false;
    while (true) {
        if (stop_.load(std::memory_order_acquire)) {
            stopped = true;
            break;
        }
        if (Clock::now() >= until) break;
        iteration(true, until);
    }
    if (stopped) stop_.store(false, std::memory_order_release);
    auto total = std::chrono::duration_cast<Micros>(Clock::now() - t0).count();
    u64 idle = ctr.idle_us.load(std::memory_order_relaxed) - idle_before;
    if (static_cast<u64>(total) > idle) Counters::add(ctr.busy_us, static_cast<u64>(total) - idle);
    return stopped;
}

void LoopCore::shutdown_internal() { resolver_.reset(); }

Resolver& LoopCore::internal_resolver() {
    if (!resolver_) resolver_ = std::make_unique<Resolver>(owner, 2);
    return *resolver_;
}

}  // namespace detail
}  // namespace mn::net
