// Rate measurement and short histories for graphs.
#pragma once

#include <algorithm>
#include <vector>

#include "base/types.hpp"

namespace mn::engine {

// Bytes/second over a sliding window of 1-second buckets, plus a smoothed
// value for display (EWMA). Call add() as bytes move and tick() once a second.
class RateMeter {
public:
    explicit RateMeter(int window_seconds = 5) : buckets_(static_cast<size_t>(std::max(window_seconds, 1)), 0) {}
    void add(u64 bytes) {
        current_ += bytes;
        total_ += bytes;
    }
    void tick() {
        buckets_[pos_] = current_;
        pos_ = (pos_ + 1) % buckets_.size();
        current_ = 0;
        u64 sum = 0;
        for (u64 b : buckets_) sum += b;
        rate_ = static_cast<double>(sum) / static_cast<double>(buckets_.size());
        smooth_ = smooth_ == 0 ? rate_ : smooth_ * 0.6 + rate_ * 0.4;
        if (smooth_ < 1) smooth_ = 0;
        if (last_second() > 0) ++seconds_with_data_;
    }
    double rate() const { return rate_; }        // window average
    double smooth() const { return smooth_; }    // for display
    u64 total() const { return total_; }
    u64 last_second() const { return buckets_[(pos_ + buckets_.size() - 1) % buckets_.size()]; }

private:
    std::vector<u64> buckets_;
    size_t pos_ = 0;
    u64 current_ = 0;
    u64 total_ = 0;
    double rate_ = 0;
    double smooth_ = 0;
    u64 seconds_with_data_ = 0;
};

// Fixed-size history of samples (oldest first when exported).
class History {
public:
    explicit History(size_t capacity) : data_(capacity, 0.f) {}
    void push(float v) {
        data_[pos_] = v;
        pos_ = (pos_ + 1) % data_.size();
        if (count_ < data_.size()) ++count_;
    }
    std::vector<float> values(size_t max = SIZE_MAX) const {
        size_t n = std::min(count_, max);
        std::vector<float> out(n);
        for (size_t i = 0; i < n; ++i) out[i] = data_[(pos_ + data_.size() - n + i) % data_.size()];
        return out;
    }
    float max_value() const {
        float m = 0;
        for (size_t i = 0; i < count_; ++i) m = std::max(m, data_[i]);
        return m;
    }

private:
    std::vector<float> data_;
    size_t pos_ = 0;
    size_t count_ = 0;
};

}  // namespace mn::engine
