// Animation helpers: frame-rate independent smoothing, springs and easing, and
// a per-widget animation store keyed by widget id.
#pragma once

#include <cmath>
#include <unordered_map>

#include "base/types.hpp"

namespace mn::ui {

// Moves `current` toward `target` exponentially; `speed` ~ 1/time-constant.
inline float approach(float current, float target, float speed, float dt) {
    float k = 1.f - std::exp(-speed * dt);
    float v = current + (target - current) * k;
    if (std::fabs(v - target) < 1e-3f) v = target;
    return v;
}

inline float ease_out_cubic(float t) {
    t = 1.f - t;
    return 1.f - t * t * t;
}
inline float ease_in_out_cubic(float t) {
    return t < 0.5f ? 4 * t * t * t : 1 - std::pow(-2 * t + 2, 3.f) / 2;
}

struct Spring {
    float x = 0, v = 0;
    // Critically-damped-ish spring; integrates with sub-steps for stability.
    void update(float target, float dt, float stiffness = 420.f, float damping = 36.f) {
        int steps = std::max(1, static_cast<int>(std::ceil(dt / (1.f / 240.f))));
        float h = dt / static_cast<float>(steps);
        for (int i = 0; i < steps; ++i) {
            float a = stiffness * (target - x) - damping * v;
            v += a * h;
            x += v * h;
        }
        if (std::fabs(target - x) < 1e-3f && std::fabs(v) < 1e-2f) {
            x = target;
            v = 0;
        }
    }
    bool settled(float target) const { return x == target && v == 0; }
};

class AnimStore {
public:
    // Smoothly animates a value for widget `id` toward `target`. Returns the
    // current value. `speed` is the approach rate (higher = snappier).
    float animate(u64 id, float target, float speed = 18.f) {
        auto [it, inserted] = values_.try_emplace(id, Entry{target, frame_});
        Entry& e = it->second;
        e.last_used = frame_;
        if (inserted) return target;
        e.value = approach(e.value, target, speed, dt_);
        if (e.value != target) active_ = true;
        return e.value;
    }
    // Same, but starts from `initial` the first time (for enter animations).
    float animate_from(u64 id, float initial, float target, float speed = 18.f) {
        auto [it, inserted] = values_.try_emplace(id, Entry{initial, frame_});
        Entry& e = it->second;
        e.last_used = frame_;
        e.value = approach(e.value, target, speed, dt_);
        if (e.value != target) active_ = true;
        return e.value;
    }
    void begin_frame(float dt) {
        dt_ = std::min(dt, 0.1f);
        active_ = false;
        ++frame_;
        if (frame_ % 600 == 0) {
            for (auto it = values_.begin(); it != values_.end();)
                it = (frame_ - it->second.last_used > 600) ? values_.erase(it) : std::next(it);
        }
    }
    // True when any value is still moving: the app keeps rendering frames.
    bool active() const { return active_; }
    float dt() const { return dt_; }

private:
    struct Entry {
        float value;
        u64 last_used;
    };
    std::unordered_map<u64, Entry> values_;
    float dt_ = 1.f / 60.f;
    u64 frame_ = 0;
    bool active_ = false;
};

}  // namespace mn::ui
