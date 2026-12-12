// Randomness. `random_bytes` uses the OS CSPRNG (BCryptGenRandom / getrandom)
// and is suitable for keys and peer ids. The fast generator is a per-thread
// xoshiro256** seeded from the OS, for shuffling and protocol jitter.
#pragma once

#include <algorithm>
#include <utility>

#include "base/types.hpp"

namespace mn {

void random_bytes(MutByteSpan out);  // cryptographically secure
u64 secure_random_u64();

u64 random_u64();  // fast, thread-local
u32 random_u32();
// Uniform integer in [lo, hi] (inclusive).
u64 random_range(u64 lo, u64 hi);
double random_unit();  // [0, 1)

template <class It>
void random_shuffle(It first, It last) {
    auto n = last - first;
    for (decltype(n) i = n - 1; i > 0; --i) {
        auto j = static_cast<decltype(n)>(random_range(0, static_cast<u64>(i)));
        using std::swap;
        swap(first[i], first[j]);
    }
}

}  // namespace mn
