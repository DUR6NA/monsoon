// SHA-1 and SHA-256 block functions using the ARMv8 cryptography extensions
// (SHA1C/SHA1P/SHA1M/SHA1H/SHA1SU0/SHA1SU1 and SHA256H/SHA256H2/SHA256SU0/
// SHA256SU1). Only built on AArch64. The functions must only be called after
// sha_arm_supported() returned true.
//
// GCC and Clang need the crypto feature enabled for the intrinsics. It is
// enabled for this translation unit only (the build stays baseline armv8-a
// elsewhere); nothing in this file executes a crypto instruction unless the
// runtime check passed.
#if defined(__aarch64__) || defined(_M_ARM64)

#if defined(_WIN32)
#include <windows.h>
#endif
#if defined(__linux__)
#include <sys/auxv.h>
#endif

#if defined(_MSC_VER) && !defined(__clang__)
#include <arm64_neon.h>
#else
#include <arm_neon.h>
#endif

#include "base/types.hpp"

// Enable the crypto extension for the functions defined below only.
#if defined(__clang__)
#pragma clang attribute push(__attribute__((target("crypto"))), apply_to = function)
#elif defined(__GNUC__)
#pragma GCC push_options
#pragma GCC target("+crypto")
#endif

namespace mn::crypto::detail {

#if defined(__linux__)
#ifndef AT_HWCAP
#define AT_HWCAP 16
#endif
// From <asm/hwcap.h> (arm64): HWCAP_SHA1 = 1 << 5, HWCAP_SHA2 = 1 << 6.
static constexpr unsigned long kHwcapSha1 = 1ul << 5;
static constexpr unsigned long kHwcapSha2 = 1ul << 6;
#endif

bool sha1_arm_supported() {
#if defined(_WIN32)
    return IsProcessorFeaturePresent(PF_ARM_V8_CRYPTO_INSTRUCTIONS_AVAILABLE) != 0;
#elif defined(__linux__)
    return (getauxval(AT_HWCAP) & kHwcapSha1) != 0;
#else
    return false;
#endif
}

bool sha256_arm_supported() {
#if defined(_WIN32)
    return IsProcessorFeaturePresent(PF_ARM_V8_CRYPTO_INSTRUCTIONS_AVAILABLE) != 0;
#elif defined(__linux__)
    return (getauxval(AT_HWCAP) & kHwcapSha2) != 0;
#else
    return false;
#endif
}

static inline uint32x4_t load_be_u32x4(const u8* p) {
    return vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(p)));
}

// ---------------------------------------------------------------------------
// SHA-1
//
// ABCD holds a,b,c,d in lanes 0..3. For each group of 4 rounds:
//   e_next = SHA1H(a)      (= rol(a, 30), the e after the 4 rounds)
//   ABCD   = SHA1{C,P,M}(ABCD, e, W[g] + K)
// The schedule is W[g+4] = SHA1SU1(SHA1SU0(W[g], W[g+1], W[g+2]), W[g+3]),
// computed into the register of W[g] once its rounds have been issued.
// ---------------------------------------------------------------------------

#define MN_SHA1_GROUP(FN, Kv, W, E_IN, E_OUT)                 \
    E_OUT = vsha1h_u32(vgetq_lane_u32(ABCD, 0));              \
    ABCD = FN(ABCD, E_IN, vaddq_u32(W, Kv))

#define MN_SHA1_SCHED(W0, W1, W2, W3) W0 = vsha1su1q_u32(vsha1su0q_u32(W0, W1, W2), W3)

void sha1_blocks_armv8(u32 state[5], const u8* data, size_t nblocks) {
    const uint32x4_t K0 = vdupq_n_u32(0x5A827999);
    const uint32x4_t K1 = vdupq_n_u32(0x6ED9EBA1);
    const uint32x4_t K2 = vdupq_n_u32(0x8F1BBCDC);
    const uint32x4_t K3 = vdupq_n_u32(0xCA62C1D6);

    uint32x4_t ABCD = vld1q_u32(&state[0]);
    uint32_t E0 = state[4];

    for (size_t blk = 0; blk < nblocks; ++blk, data += 64) {
        const uint32x4_t ABCD_SAVE = ABCD;
        const uint32_t E0_SAVE = E0;
        uint32_t E1;

        uint32x4_t M0 = load_be_u32x4(data + 0);
        uint32x4_t M1 = load_be_u32x4(data + 16);
        uint32x4_t M2 = load_be_u32x4(data + 32);
        uint32x4_t M3 = load_be_u32x4(data + 48);

        // Rounds 0-19: choose
        MN_SHA1_GROUP(vsha1cq_u32, K0, M0, E0, E1);  // g = 0
        MN_SHA1_SCHED(M0, M1, M2, M3);               // W4
        MN_SHA1_GROUP(vsha1cq_u32, K0, M1, E1, E0);  // g = 1
        MN_SHA1_SCHED(M1, M2, M3, M0);               // W5
        MN_SHA1_GROUP(vsha1cq_u32, K0, M2, E0, E1);  // g = 2
        MN_SHA1_SCHED(M2, M3, M0, M1);               // W6
        MN_SHA1_GROUP(vsha1cq_u32, K0, M3, E1, E0);  // g = 3
        MN_SHA1_SCHED(M3, M0, M1, M2);               // W7
        MN_SHA1_GROUP(vsha1cq_u32, K0, M0, E0, E1);  // g = 4
        MN_SHA1_SCHED(M0, M1, M2, M3);               // W8
        // Rounds 20-39: parity
        MN_SHA1_GROUP(vsha1pq_u32, K1, M1, E1, E0);  // g = 5
        MN_SHA1_SCHED(M1, M2, M3, M0);               // W9
        MN_SHA1_GROUP(vsha1pq_u32, K1, M2, E0, E1);  // g = 6
        MN_SHA1_SCHED(M2, M3, M0, M1);               // W10
        MN_SHA1_GROUP(vsha1pq_u32, K1, M3, E1, E0);  // g = 7
        MN_SHA1_SCHED(M3, M0, M1, M2);               // W11
        MN_SHA1_GROUP(vsha1pq_u32, K1, M0, E0, E1);  // g = 8
        MN_SHA1_SCHED(M0, M1, M2, M3);               // W12
        MN_SHA1_GROUP(vsha1pq_u32, K1, M1, E1, E0);  // g = 9
        MN_SHA1_SCHED(M1, M2, M3, M0);               // W13
        // Rounds 40-59: majority
        MN_SHA1_GROUP(vsha1mq_u32, K2, M2, E0, E1);  // g = 10
        MN_SHA1_SCHED(M2, M3, M0, M1);               // W14
        MN_SHA1_GROUP(vsha1mq_u32, K2, M3, E1, E0);  // g = 11
        MN_SHA1_SCHED(M3, M0, M1, M2);               // W15
        MN_SHA1_GROUP(vsha1mq_u32, K2, M0, E0, E1);  // g = 12
        MN_SHA1_SCHED(M0, M1, M2, M3);               // W16
        MN_SHA1_GROUP(vsha1mq_u32, K2, M1, E1, E0);  // g = 13
        MN_SHA1_SCHED(M1, M2, M3, M0);               // W17
        MN_SHA1_GROUP(vsha1mq_u32, K2, M2, E0, E1);  // g = 14
        MN_SHA1_SCHED(M2, M3, M0, M1);               // W18
        // Rounds 60-79: parity
        MN_SHA1_GROUP(vsha1pq_u32, K3, M3, E1, E0);  // g = 15
        MN_SHA1_SCHED(M3, M0, M1, M2);               // W19
        MN_SHA1_GROUP(vsha1pq_u32, K3, M0, E0, E1);  // g = 16
        MN_SHA1_GROUP(vsha1pq_u32, K3, M1, E1, E0);  // g = 17
        MN_SHA1_GROUP(vsha1pq_u32, K3, M2, E0, E1);  // g = 18
        MN_SHA1_GROUP(vsha1pq_u32, K3, M3, E1, E0);  // g = 19

        ABCD = vaddq_u32(ABCD, ABCD_SAVE);
        E0 += E0_SAVE;
    }

    vst1q_u32(&state[0], ABCD);
    state[4] = E0;
}

#undef MN_SHA1_GROUP
#undef MN_SHA1_SCHED

// ---------------------------------------------------------------------------
// SHA-256
//
// ABCD = a..d (lanes 0..3), EFGH = e..h. For each group of 4 rounds:
//   WK = W[g] + K[4g..4g+3]
//   ABCD' = SHA256H(ABCD, EFGH, WK);  EFGH' = SHA256H2(EFGH, ABCD, WK)
// (SHA256H2 takes the ABCD from *before* SHA256H.) Schedule:
//   W[g+4] = SHA256SU1(SHA256SU0(W[g], W[g+1]), W[g+2], W[g+3]).
// ---------------------------------------------------------------------------

static const u32 kSha256K[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};

#define MN_SHA256_GROUP(g, W)                                   \
    WK = vaddq_u32(W, vld1q_u32(&kSha256K[4 * (g)]));           \
    PREV = ABCD;                                                \
    ABCD = vsha256hq_u32(ABCD, EFGH, WK);                       \
    EFGH = vsha256h2q_u32(EFGH, PREV, WK)

#define MN_SHA256_SCHED(W0, W1, W2, W3) W0 = vsha256su1q_u32(vsha256su0q_u32(W0, W1), W2, W3)

void sha256_blocks_armv8(u32 state[8], const u8* data, size_t nblocks) {
    uint32x4_t ABCD = vld1q_u32(&state[0]);
    uint32x4_t EFGH = vld1q_u32(&state[4]);

    for (size_t blk = 0; blk < nblocks; ++blk, data += 64) {
        const uint32x4_t ABCD_SAVE = ABCD;
        const uint32x4_t EFGH_SAVE = EFGH;
        uint32x4_t WK, PREV;

        uint32x4_t M0 = load_be_u32x4(data + 0);
        uint32x4_t M1 = load_be_u32x4(data + 16);
        uint32x4_t M2 = load_be_u32x4(data + 32);
        uint32x4_t M3 = load_be_u32x4(data + 48);

        MN_SHA256_GROUP(0, M0);
        MN_SHA256_SCHED(M0, M1, M2, M3);  // W4
        MN_SHA256_GROUP(1, M1);
        MN_SHA256_SCHED(M1, M2, M3, M0);  // W5
        MN_SHA256_GROUP(2, M2);
        MN_SHA256_SCHED(M2, M3, M0, M1);  // W6
        MN_SHA256_GROUP(3, M3);
        MN_SHA256_SCHED(M3, M0, M1, M2);  // W7
        MN_SHA256_GROUP(4, M0);
        MN_SHA256_SCHED(M0, M1, M2, M3);  // W8
        MN_SHA256_GROUP(5, M1);
        MN_SHA256_SCHED(M1, M2, M3, M0);  // W9
        MN_SHA256_GROUP(6, M2);
        MN_SHA256_SCHED(M2, M3, M0, M1);  // W10
        MN_SHA256_GROUP(7, M3);
        MN_SHA256_SCHED(M3, M0, M1, M2);  // W11
        MN_SHA256_GROUP(8, M0);
        MN_SHA256_SCHED(M0, M1, M2, M3);  // W12
        MN_SHA256_GROUP(9, M1);
        MN_SHA256_SCHED(M1, M2, M3, M0);  // W13
        MN_SHA256_GROUP(10, M2);
        MN_SHA256_SCHED(M2, M3, M0, M1);  // W14
        MN_SHA256_GROUP(11, M3);
        MN_SHA256_SCHED(M3, M0, M1, M2);  // W15
        MN_SHA256_GROUP(12, M0);
        MN_SHA256_GROUP(13, M1);
        MN_SHA256_GROUP(14, M2);
        MN_SHA256_GROUP(15, M3);

        ABCD = vaddq_u32(ABCD, ABCD_SAVE);
        EFGH = vaddq_u32(EFGH, EFGH_SAVE);
    }

    vst1q_u32(&state[0], ABCD);
    vst1q_u32(&state[4], EFGH);
}

#undef MN_SHA256_GROUP
#undef MN_SHA256_SCHED

}  // namespace mn::crypto::detail

#if defined(__clang__)
#pragma clang attribute pop
#elif defined(__GNUC__)
#pragma GCC pop_options
#endif

#endif  // AArch64
