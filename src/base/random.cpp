#include "base/random.hpp"

#include <cstring>

#ifdef _WIN32
#include <windows.h>
#include <bcrypt.h>
#else
#include <sys/random.h>
#include <cerrno>
#endif

namespace mn {

void random_bytes(MutByteSpan out) {
#ifdef _WIN32
    BCryptGenRandom(nullptr, out.data(), static_cast<ULONG>(out.size()), BCRYPT_USE_SYSTEM_PREFERRED_RNG);
#else
    size_t done = 0;
    while (done < out.size()) {
        ssize_t n = getrandom(out.data() + done, out.size() - done, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }
        done += static_cast<size_t>(n);
    }
#endif
}

u64 secure_random_u64() {
    u64 v;
    random_bytes({reinterpret_cast<u8*>(&v), sizeof(v)});
    return v;
}

namespace {
struct Xoshiro {
    u64 s[4];
    Xoshiro() {
        random_bytes({reinterpret_cast<u8*>(s), sizeof(s)});
        if (!(s[0] | s[1] | s[2] | s[3])) s[0] = 0x9E3779B97F4A7C15ull;
    }
    static u64 rotl(u64 x, int k) { return (x << k) | (x >> (64 - k)); }
    u64 next() {
        u64 result = rotl(s[1] * 5, 7) * 9;
        u64 t = s[1] << 17;
        s[2] ^= s[0];
        s[3] ^= s[1];
        s[1] ^= s[2];
        s[0] ^= s[3];
        s[2] ^= t;
        s[3] = rotl(s[3], 45);
        return result;
    }
};
thread_local Xoshiro g_rng;
}  // namespace

u64 random_u64() { return g_rng.next(); }
u32 random_u32() { return static_cast<u32>(g_rng.next() >> 32); }

u64 random_range(u64 lo, u64 hi) {
    if (hi <= lo) return lo;
    u64 span = hi - lo + 1;
    if (span == 0) return random_u64();  // full 64-bit range
    // Lemire-style rejection to avoid modulo bias.
    u64 limit = UINT64_MAX - (UINT64_MAX % span);
    u64 v;
    do v = random_u64();
    while (v >= limit);
    return lo + v % span;
}

double random_unit() { return static_cast<double>(random_u64() >> 11) * (1.0 / 9007199254740992.0); }

}  // namespace mn
