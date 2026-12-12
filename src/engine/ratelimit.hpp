// Hierarchical token-bucket bandwidth limiting (global -> torrent -> peer
// class), single-threaded (network thread).
//
// A transfer passes through a *path* of channels (e.g. {global_down,
// torrent_down}). `take()` grants up to the requested bytes from every channel
// on the path; when nothing is available the caller registers a waiter and is
// woken after the next refill, in FIFO order so peers share bandwidth fairly.
// Data that has already arrived (uTP) is charged with `charge()`, which may
// drive a channel into debt so the sender gets paused until it's paid back.
#pragma once

#include <deque>
#include <functional>
#include <vector>

#include "base/types.hpp"

namespace mn::engine {

class RateLimiter {
public:
    using Id = u32;
    static constexpr Id kNone = 0;

    Id create(i64 limit_bytes_per_sec = 0);  // 0 = unlimited
    void destroy(Id id);
    void set_limit(Id id, i64 limit);
    i64 limit(Id id) const;

    // Grants min(want, available on every channel of `path`) immediately.
    // Channels with no limit never constrain. Returns 0 when a limited channel
    // is empty OR already has waiters (newcomers queue behind them: fairness).
    i64 take(const std::vector<Id>& path, i64 want);
    // Charges bytes unconditionally (may create debt).
    void charge(const std::vector<Id>& path, i64 bytes);
    // True if every limited channel on the path has positive tokens.
    bool available(const std::vector<Id>& path) const;

    // Queues a request for `want` bytes. On a later tick() the refilled tokens
    // are shared among waiters in FIFO order and `granted(bytes)` is called
    // (bytes > 0, already charged). Re-waiting with the same key replaces the
    // previous registration. If a channel on the path is destroyed the
    // callback fires with 0.
    void wait(u64 key, std::vector<Id> path, i64 want, std::function<void(i64)> granted);
    void cancel(u64 key);
    // Number of waiters whose path includes `id` (diagnostics: "peers waiting
    // on your download limit").
    int waiting_on(Id id) const;

    // Refills all channels for the elapsed time and wakes waiters. Call every
    // ~50–100 ms from the network thread.
    void tick(Duration elapsed);

    // Bytes that passed through a channel since creation (for rate display).
    u64 total(Id id) const;

private:
    struct Channel {
        bool used = false;
        i64 limit = 0;
        double tokens = 0;
        u64 total = 0;
        int waiters = 0;
    };
    struct Waiter {
        u64 key;
        std::vector<Id> path;
        i64 want;
        std::function<void(i64)> granted;
    };
    Channel* get(Id id);
    const Channel* get(Id id) const;
    std::vector<Channel> channels_{Channel{}};  // index 0 unused
    std::vector<Id> free_;
    std::deque<Waiter> waiters_;
};

}  // namespace mn::engine
