// Cross-checks every SHA implementation available on this CPU (SHA-NI,
// ARMv8 crypto extensions) against the portable one, and prints throughput.
#include <chrono>
#include <cstdio>
#include <cstring>
#include <random>
#include <string>

#include "base/byte_io.hpp"
#include "base/test.hpp"
#include "crypto/sha1.hpp"
#include "crypto/sha256.hpp"
#include "crypto/sha_dispatch.hpp"

namespace mn::crypto::detail {
const ShaImpl* sha_impl_candidates(size_t* count);
}

using namespace mn;
using namespace mn::crypto;
using namespace mn::crypto::detail;

namespace {

Bytes random_bytes_seeded(std::mt19937_64& rng, size_t n) {
    Bytes b(n);
    for (auto& x : b) x = static_cast<u8>(rng());
    return b;
}

// Full message digest with an explicit block function (Merkle-Damgard padding).
template <size_t Words, size_t OutWords>
std::array<u8, OutWords * 4> digest_with(void (*blocks)(u32*, const u8*, size_t), const u32 (&iv)[Words],
                                         ByteSpan msg) {
    u32 st[Words];
    std::memcpy(st, iv, sizeof(st));
    size_t full = msg.size() / 64;
    if (full) blocks(st, msg.data(), full);
    u8 tail[128] = {};
    size_t rem = msg.size() - full * 64;
    if (rem) std::memcpy(tail, msg.data() + full * 64, rem);
    tail[rem] = 0x80;
    size_t tail_len = rem < 56 ? 64 : 128;
    store_be64(tail + tail_len - 8, static_cast<u64>(msg.size()) * 8);
    blocks(st, tail, tail_len / 64);
    std::array<u8, OutWords * 4> out{};
    for (size_t i = 0; i < OutWords; ++i) store_be32(out.data() + 4 * i, st[i]);
    return out;
}

constexpr u32 kSha1Iv[5] = {0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476, 0xC3D2E1F0};
constexpr u32 kSha256Iv[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                              0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};

}  // namespace

TEST(sha_hw_candidates_listed) {
    size_t n = 0;
    const ShaImpl* impls = sha_impl_candidates(&n);
    REQUIRE(n >= 1);
    CHECK_EQ(std::string(impls[n - 1].sha1_name), std::string("portable"));
    CHECK_EQ(std::string(impls[n - 1].sha256_name), std::string("portable"));
    std::fprintf(stderr, "    selected: sha1=%s sha256=%s (%zu candidate set(s))\n", sha1_impl_name(),
                 sha256_impl_name(), n);
}

TEST(sha_hw_matches_portable_random) {
    size_t n = 0;
    const ShaImpl* impls = sha_impl_candidates(&n);
    std::mt19937_64 rng(12345);
    for (size_t k = 0; k + 1 < n; ++k) {
        const ShaImpl& hw = impls[k];
        for (int iter = 0; iter < 3000; ++iter) {
            size_t len = iter < 300 ? static_cast<size_t>(iter) : static_cast<size_t>(rng() % 5000);
            Bytes m = random_bytes_seeded(rng, len);
            auto a1 = digest_with<5, 5>(hw.sha1, kSha1Iv, m);
            auto b1 = digest_with<5, 5>(sha1_blocks_portable, kSha1Iv, m);
            auto a2 = digest_with<8, 8>(hw.sha256, kSha256Iv, m);
            auto b2 = digest_with<8, 8>(sha256_blocks_portable, kSha256Iv, m);
            CHECK(a1 == b1);
            CHECK(a2 == b2);
            if (a1 != b1 || a2 != b2) {
                std::fprintf(stderr, "    mismatch impl=%s/%s len=%zu\n", hw.sha1_name, hw.sha256_name, len);
                return;
            }
        }
    }
}

TEST(sha_hw_multiblock_and_state_chaining) {
    // Many blocks in one call must equal one block per call, from arbitrary states.
    size_t n = 0;
    const ShaImpl* impls = sha_impl_candidates(&n);
    std::mt19937_64 rng(999);
    for (size_t k = 0; k < n; ++k) {
        for (int iter = 0; iter < 200; ++iter) {
            size_t nb = 1 + rng() % 40;
            Bytes m = random_bytes_seeded(rng, nb * 64);
            u32 s1a[5], s1b[5], s1p[5];
            u32 s2a[8], s2b[8], s2p[8];
            for (auto& x : s1a) x = static_cast<u32>(rng());
            for (auto& x : s2a) x = static_cast<u32>(rng());
            std::memcpy(s1b, s1a, sizeof(s1a));
            std::memcpy(s1p, s1a, sizeof(s1a));
            std::memcpy(s2b, s2a, sizeof(s2a));
            std::memcpy(s2p, s2a, sizeof(s2a));
            impls[k].sha1(s1a, m.data(), nb);
            impls[k].sha256(s2a, m.data(), nb);
            for (size_t b = 0; b < nb; ++b) {
                impls[k].sha1(s1b, m.data() + 64 * b, 1);
                impls[k].sha256(s2b, m.data() + 64 * b, 1);
            }
            sha1_blocks_portable(s1p, m.data(), nb);
            sha256_blocks_portable(s2p, m.data(), nb);
            CHECK(std::memcmp(s1a, s1b, sizeof(s1a)) == 0);
            CHECK(std::memcmp(s1a, s1p, sizeof(s1a)) == 0);
            CHECK(std::memcmp(s2a, s2b, sizeof(s2a)) == 0);
            CHECK(std::memcmp(s2a, s2p, sizeof(s2a)) == 0);
        }
    }
}

TEST(sha_hw_unaligned_input) {
    size_t n = 0;
    const ShaImpl* impls = sha_impl_candidates(&n);
    std::mt19937_64 rng(4242);
    Bytes buf = random_bytes_seeded(rng, 64 * 9 + 16);
    for (size_t k = 0; k < n; ++k) {
        for (size_t off = 0; off < 16; ++off) {
            u32 a[8], b[8];
            std::memcpy(a, kSha256Iv, sizeof(a));
            std::memcpy(b, kSha256Iv, sizeof(b));
            impls[k].sha256(a, buf.data() + off, 9);
            sha256_blocks_portable(b, buf.data() + off, 9);
            CHECK(std::memcmp(a, b, sizeof(a)) == 0);
            u32 c[5], d[5];
            std::memcpy(c, kSha1Iv, sizeof(c));
            std::memcpy(d, kSha1Iv, sizeof(d));
            impls[k].sha1(c, buf.data() + off, 9);
            sha1_blocks_portable(d, buf.data() + off, 9);
            CHECK(std::memcmp(c, d, sizeof(c)) == 0);
        }
    }
}

TEST(sha_hw_benchmark) {
    size_t n = 0;
    const ShaImpl* impls = sha_impl_candidates(&n);
    Bytes buf(8u << 20);
    std::mt19937_64 rng(1);
    for (auto& x : buf) x = static_cast<u8>(rng());
    const size_t nb = buf.size() / 64;
    for (size_t k = 0; k < n; ++k) {
        auto bench = [&](auto fn, size_t words) {
            u32 st[8] = {};
            (void)words;
            fn(st, buf.data(), nb);  // warm up
            int reps = 0;
            auto t0 = std::chrono::steady_clock::now();
            double secs = 0;
            do {
                fn(st, buf.data(), nb);
                ++reps;
                secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
            } while (secs < 0.25);
            return static_cast<double>(buf.size()) * reps / secs / 1e6;
        };
        double s1 = bench(impls[k].sha1, 5);
        double s2 = bench(impls[k].sha256, 8);
        std::fprintf(stderr, "    bench sha1 %-8s %8.0f MB/s   sha256 %-8s %8.0f MB/s\n", impls[k].sha1_name, s1,
                     impls[k].sha256_name, s2);
    }
}
