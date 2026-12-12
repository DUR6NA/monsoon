#include "engine/ratelimit.hpp"

#include <algorithm>
#include <cmath>

namespace mn::engine {

RateLimiter::Channel* RateLimiter::get(Id id) {
    if (id == kNone || id >= channels_.size() || !channels_[id].used) return nullptr;
    return &channels_[id];
}
const RateLimiter::Channel* RateLimiter::get(Id id) const {
    if (id == kNone || id >= channels_.size() || !channels_[id].used) return nullptr;
    return &channels_[id];
}

RateLimiter::Id RateLimiter::create(i64 limit) {
    Id id;
    if (!free_.empty()) {
        id = free_.back();
        free_.pop_back();
    } else {
        id = static_cast<Id>(channels_.size());
        channels_.emplace_back();
    }
    Channel& c = channels_[id];
    c = Channel{};
    c.used = true;
    c.limit = std::max<i64>(0, limit);
    c.tokens = static_cast<double>(c.limit) * 0.1;  // small initial allowance
    return id;
}

void RateLimiter::destroy(Id id) {
    if (Channel* c = get(id)) {
        c->used = false;
        free_.push_back(id);
        // Drop waiters referencing this channel; wake them so they re-evaluate.
        std::vector<std::function<void(i64)>> wake;
        for (auto it = waiters_.begin(); it != waiters_.end();) {
            if (std::find(it->path.begin(), it->path.end(), id) != it->path.end()) {
                for (Id other : it->path)
                    if (Channel* oc = get(other)) --oc->waiters;
                wake.push_back(std::move(it->granted));
                it = waiters_.erase(it);
            } else {
                ++it;
            }
        }
        for (auto& w : wake)
            if (w) w(0);
    }
}

void RateLimiter::set_limit(Id id, i64 limit) {
    if (Channel* c = get(id)) {
        c->limit = std::max<i64>(0, limit);
        if (c->limit == 0) c->tokens = 0;
        else c->tokens = std::min(c->tokens, static_cast<double>(c->limit) * 0.5);
    }
}

i64 RateLimiter::limit(Id id) const {
    const Channel* c = get(id);
    return c ? c->limit : 0;
}

bool RateLimiter::available(const std::vector<Id>& path) const {
    for (Id id : path) {
        const Channel* c = get(id);
        if (c && c->limit > 0 && c->tokens < 1.0) return false;
    }
    return true;
}

i64 RateLimiter::take(const std::vector<Id>& path, i64 want) {
    if (want <= 0) return 0;
    double grant = static_cast<double>(want);
    for (Id id : path) {
        Channel* c = get(id);
        if (!c || c->limit == 0) continue;
        if (c->tokens < 1.0 || c->waiters > 0) return 0;
        grant = std::min(grant, c->tokens);
    }
    i64 g = static_cast<i64>(std::floor(grant));
    if (g <= 0) return 0;
    for (Id id : path) {
        Channel* c = get(id);
        if (!c) continue;
        c->total += static_cast<u64>(g);
        if (c->limit > 0) c->tokens -= static_cast<double>(g);
    }
    return g;
}

void RateLimiter::charge(const std::vector<Id>& path, i64 bytes) {
    if (bytes <= 0) return;
    for (Id id : path) {
        Channel* c = get(id);
        if (!c) continue;
        c->total += static_cast<u64>(bytes);
        if (c->limit > 0) {
            c->tokens -= static_cast<double>(bytes);
            // Bound the debt to ~2 s so a burst can't starve a peer forever.
            c->tokens = std::max(c->tokens, -2.0 * static_cast<double>(c->limit));
        }
    }
}

void RateLimiter::wait(u64 key, std::vector<Id> path, i64 want, std::function<void(i64)> granted) {
    cancel(key);
    for (Id id : path)
        if (Channel* c = get(id)) ++c->waiters;
    waiters_.push_back(Waiter{key, std::move(path), std::max<i64>(1, want), std::move(granted)});
}

void RateLimiter::cancel(u64 key) {
    for (auto it = waiters_.begin(); it != waiters_.end(); ++it) {
        if (it->key != key) continue;
        for (Id id : it->path)
            if (Channel* c = get(id)) --c->waiters;
        waiters_.erase(it);
        return;
    }
}

int RateLimiter::waiting_on(Id id) const {
    const Channel* c = get(id);
    return c ? c->waiters : 0;
}

u64 RateLimiter::total(Id id) const {
    const Channel* c = get(id);
    return c ? c->total : 0;
}

void RateLimiter::tick(Duration elapsed) {
    double secs = std::chrono::duration<double>(elapsed).count();
    if (secs <= 0) return;
    secs = std::min(secs, 1.0);
    for (auto& c : channels_) {
        if (!c.used || c.limit == 0) continue;
        double cap = static_cast<double>(c.limit) * 0.5;  // at most half a second of burst
        c.tokens = std::min(cap, c.tokens + static_cast<double>(c.limit) * secs);
    }
    // Share the refilled tokens among waiters in FIFO order. Each waiter gets
    // at most its fair share of every limited channel on its path.
    std::vector<std::pair<std::function<void(i64)>, i64>> fire;
    for (auto it = waiters_.begin(); it != waiters_.end();) {
        double grant = static_cast<double>(it->want);
        for (Id id : it->path) {
            Channel* c = get(id);
            if (!c || c->limit == 0) continue;
            double share = c->tokens / std::max(1, c->waiters);
            grant = std::min(grant, share);
        }
        i64 g = static_cast<i64>(std::floor(grant));
        if (g < 1) {
            ++it;
            continue;
        }
        for (Id id : it->path) {
            if (Channel* c = get(id)) {
                --c->waiters;
                c->total += static_cast<u64>(g);
                if (c->limit > 0) c->tokens -= static_cast<double>(g);
            }
        }
        fire.emplace_back(std::move(it->granted), g);
        it = waiters_.erase(it);
    }
    for (auto& [cb, g] : fire)
        if (cb) cb(g);
}

}  // namespace mn::engine
