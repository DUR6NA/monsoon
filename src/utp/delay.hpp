// One-way delay history for LEDBAT (RFC 6817 section 3.4).
//
// Samples are 32-bit wrapping microsecond differences between two unsynchronized
// clocks, so only their differences mean anything. The base delay is the minimum
// sample over a rolling window (kept as a ring of per-interval minimums); the
// current delay is the minimum of the last few samples, which filters out
// single-packet noise. queuing() = current - base.
#pragma once

#include <algorithm>

#include "base/types.hpp"
#include "utp/packet.hpp"

namespace mn::utp {

class DelayHistory {
public:
    static constexpr size_t kBuckets = 6;
    static constexpr size_t kCurrent = 3;
    // A sample this far above the base can only be a clock jump: start over.
    static constexpr u32 kResetThresholdUs = 20'000'000;

    void configure(Duration window) {
        bucket_len_ = std::max<Duration>(window / static_cast<int>(kBuckets), Duration(1s));
    }

    void clear() {
        nbuckets_ = 0;
        ncur_ = 0;
        cur_idx_ = 0;
    }

    bool valid() const { return nbuckets_ > 0; }

    void add(u32 sample, TimePoint now) {
        if (nbuckets_ > 0 && !wrap_less32(sample, base_) && sample - base_ > kResetThresholdUs) clear();
        if (nbuckets_ == 0) {
            head_ = 0;
            nbuckets_ = 1;
            buckets_[0] = sample;
            base_ = sample;
            bucket_start_ = now;
        } else {
            if (now - bucket_start_ >= bucket_len_) {
                auto elapsed = static_cast<size_t>((now - bucket_start_) / bucket_len_);
                for (size_t i = 0; i < std::min(elapsed, kBuckets); ++i) {
                    head_ = (head_ + 1) % kBuckets;
                    buckets_[head_] = sample;
                    nbuckets_ = std::min(nbuckets_ + 1, kBuckets);
                }
                bucket_start_ += bucket_len_ * static_cast<int>(std::min<size_t>(elapsed, 1u << 20));
                if (now - bucket_start_ >= bucket_len_) bucket_start_ = now;
                recompute_base();
            } else if (wrap_less32(sample, buckets_[head_])) {
                buckets_[head_] = sample;
            }
            if (wrap_less32(sample, base_)) base_ = sample;
        }
        cur_[cur_idx_] = sample;
        cur_idx_ = (cur_idx_ + 1) % kCurrent;
        ncur_ = std::min(ncur_ + 1, kCurrent);
    }

    u32 base() const { return base_; }

    u32 value() const {
        if (ncur_ == 0) return base_;
        u32 v = cur_[0];
        for (size_t i = 1; i < ncur_; ++i)
            if (wrap_less32(cur_[i], v)) v = cur_[i];
        return v;
    }

    // Queuing delay estimate in microseconds (0 when unknown).
    u32 queuing() const {
        if (!valid()) return 0;
        u32 d = value() - base_;
        return static_cast<i32>(d) < 0 ? 0 : d;
    }

    // Moves the base up by `us` (clock-drift compensation).
    void shift(u32 us) {
        for (size_t i = 0; i < nbuckets_; ++i) buckets_[i] += us;
        base_ += us;
    }

private:
    void recompute_base() {
        base_ = buckets_[head_];
        for (size_t i = 0; i < nbuckets_; ++i)
            if (wrap_less32(buckets_[i], base_)) base_ = buckets_[i];
    }

    u32 buckets_[kBuckets]{};
    size_t nbuckets_ = 0;
    size_t head_ = 0;
    TimePoint bucket_start_{};
    Duration bucket_len_ = 20s;
    u32 cur_[kCurrent]{};
    size_t ncur_ = 0;
    size_t cur_idx_ = 0;
    u32 base_ = 0;
};

}  // namespace mn::utp
