// Rate limiting for the DHT: a token bucket for our own traffic and a
// per-source limiter that blocks IPs which flood us with queries.
#pragma once

#include <algorithm>
#include <unordered_map>

#include "base/endpoint.hpp"

namespace mn::dht {

class TokenBucket {
public:
    TokenBucket() = default;
    TokenBucket(double rate_per_second, double burst) { configure(rate_per_second, burst); }

    void configure(double rate_per_second, double burst) {
        rate_ = std::max(0.0, rate_per_second);
        burst_ = std::max(1.0, burst);
        tokens_ = burst_;
    }
    bool try_take(TimePoint now, double n = 1.0) {
        refill(now);
        if (tokens_ < n) return false;
        tokens_ -= n;
        return true;
    }
    double available(TimePoint now) {
        refill(now);
        return tokens_;
    }
    double burst() const { return burst_; }

private:
    void refill(TimePoint now) {
        if (!started_) {
            started_ = true;
            last_ = now;
            return;
        }
        if (now <= last_) return;
        const double secs = std::chrono::duration<double>(now - last_).count();
        tokens_ = std::min(burst_, tokens_ + secs * rate_);
        last_ = now;
    }
    double rate_ = 0;
    double burst_ = 1;
    double tokens_ = 1;
    TimePoint last_{};
    bool started_ = false;
};

// Counts packets per source IP in one-second windows. A source that exceeds
// `per_second` is blocked for `block_time`. At most `max_tracked` sources are
// tracked (memory cap); beyond that, untracked sources are allowed and only
// the global budget applies.
class SourceLimiter {
public:
    SourceLimiter(u32 per_second, Duration block_time, size_t max_tracked)
        : per_second_(per_second), block_(block_time), max_(max_tracked) {}

    bool allow(const IpAddress& ip, TimePoint now) {
        auto it = map_.find(ip);
        if (it == map_.end()) {
            if (map_.size() >= max_) {
                prune(now);
                if (map_.size() >= max_) return true;
            }
            map_.emplace(ip, Entry{now, 1, {}, false});
            return per_second_ >= 1;
        }
        Entry& e = it->second;
        if (e.blocked) {
            if (now < e.blocked_until) return false;
            e.blocked = false;
            e.window_start = now;
            e.count = 0;
        }
        if (now - e.window_start >= std::chrono::seconds(1)) {
            e.window_start = now;
            e.count = 0;
        }
        if (++e.count > per_second_) {
            e.blocked = true;
            e.blocked_until = now + block_;
            return false;
        }
        return true;
    }

    void prune(TimePoint now) {
        for (auto it = map_.begin(); it != map_.end();) {
            const Entry& e = it->second;
            const bool stale = e.blocked ? now >= e.blocked_until : now - e.window_start >= std::chrono::seconds(2);
            it = stale ? map_.erase(it) : std::next(it);
        }
    }

    size_t blocked(TimePoint now) const {
        size_t n = 0;
        for (const auto& [ip, e] : map_)
            if (e.blocked && now < e.blocked_until) ++n;
        return n;
    }
    size_t tracked() const { return map_.size(); }

private:
    struct Entry {
        TimePoint window_start{};
        u32 count = 0;
        TimePoint blocked_until{};
        bool blocked = false;
    };
    u32 per_second_;
    Duration block_;
    size_t max_;
    std::unordered_map<IpAddress, Entry> map_;
};

}  // namespace mn::dht
