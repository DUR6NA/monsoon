// SHA-1 and SHA-256 block functions using the x86 SHA extensions (SHA-NI).
//
// Only these functions are compiled for the SHA/SSE4.1/SSSE3 target (GCC/Clang
// function attributes); the rest of the binary stays baseline x86-64. MSVC
// allows the intrinsics without any target switch. The functions must only be
// called after sha_x86_supported() returned true.
//
// The round structure follows Intel's reference ("Intel SHA Extensions",
// Gulley et al., 2013): the message schedule for group g+1..g+3 is computed
// while the rounds of group g execute.
#if defined(__x86_64__) || defined(_M_X64)

#include <cstring>

#include "base/types.hpp"

#if defined(_MSC_VER) && !defined(__clang__)
#include <immintrin.h>
#include <intrin.h>
#define MN_SHANI_TARGET
#else
#include <cpuid.h>
#include <immintrin.h>
#define MN_SHANI_TARGET __attribute__((target("sha,sse4.1,ssse3")))
#endif

namespace mn::crypto::detail {

bool sha_x86_supported() {
#if defined(_MSC_VER) && !defined(__clang__)
    int r[4];
    __cpuid(r, 0);
    if (r[0] < 7) return false;
    __cpuid(r, 1);
    const bool ssse3 = (r[2] >> 9) & 1;
    const bool sse41 = (r[2] >> 19) & 1;
    __cpuidex(r, 7, 0);
    const bool sha = (r[1] >> 29) & 1;
    return ssse3 && sse41 && sha;
#else
    unsigned a = 0, b = 0, c = 0, d = 0;
    if (__get_cpuid_max(0, nullptr) < 7) return false;
    __cpuid(1, a, b, c, d);
    const bool ssse3 = (c >> 9) & 1;
    const bool sse41 = (c >> 19) & 1;
    __cpuid_count(7, 0, a, b, c, d);
    const bool sha = (b >> 29) & 1;
    return ssse3 && sse41 && sha;
#endif
}

// ---------------------------------------------------------------------------
// SHA-1
//
// ABCD holds the working variables with A in the highest lane; E lives in the
// highest lane of E0/E1, which alternate between "e for this group" and "ABCD
// saved for the next group's sha1nexte".
// ---------------------------------------------------------------------------

// Group g (rounds 4g..4g+3). W = message words of this group, EN = register
// receiving nexte, EO = register receiving the saved ABCD, F = round function.
#define MN_SHA1_GROUP_FIRST(W)            \
    E0 = _mm_add_epi32(E0, W);            \
    E1 = ABCD;                            \
    ABCD = _mm_sha1rnds4_epu32(ABCD, E0, 0)

// Message schedule pieces used by the groups below:
//   msg2: W[g+1] = sha1msg2(W[g+1], W[g])      for g in 3..18
//   msg1: W[g-1] = sha1msg1(W[g-1], W[g])      for g in 1..16
//   xor : W[g-2] = W[g-2] ^ W[g]               for g in 2..17
#define MN_SHA1_GROUP(EN, EO, W, F) \
    EN = _mm_sha1nexte_epu32(EN, W); \
    EO = ABCD;                       \
    ABCD = _mm_sha1rnds4_epu32(ABCD, EN, F)

MN_SHANI_TARGET
void sha1_blocks_shani(u32 state[5], const u8* data, size_t nblocks) {
    const __m128i MASK = _mm_set_epi64x(0x0001020304050607LL, 0x08090a0b0c0d0e0fLL);

    __m128i ABCD = _mm_loadu_si128(reinterpret_cast<const __m128i*>(state));
    __m128i E0 = _mm_set_epi32(static_cast<int>(state[4]), 0, 0, 0);
    ABCD = _mm_shuffle_epi32(ABCD, 0x1B);

    for (size_t blk = 0; blk < nblocks; ++blk, data += 64) {
        const __m128i ABCD_SAVE = ABCD;
        const __m128i E0_SAVE = E0;
        __m128i E1;

        __m128i M0 = _mm_shuffle_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(data + 0)), MASK);
        __m128i M1 = _mm_shuffle_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(data + 16)), MASK);
        __m128i M2 = _mm_shuffle_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(data + 32)), MASK);
        __m128i M3 = _mm_shuffle_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(data + 48)), MASK);

        // g = 0
        MN_SHA1_GROUP_FIRST(M0);
        // g = 1
        MN_SHA1_GROUP(E1, E0, M1, 0);
        M0 = _mm_sha1msg1_epu32(M0, M1);
        // g = 2
        MN_SHA1_GROUP(E0, E1, M2, 0);
        M1 = _mm_sha1msg1_epu32(M1, M2);
        M0 = _mm_xor_si128(M0, M2);
        // g = 3
        MN_SHA1_GROUP(E1, E0, M3, 0);
        M0 = _mm_sha1msg2_epu32(M0, M3);
        M2 = _mm_sha1msg1_epu32(M2, M3);
        M1 = _mm_xor_si128(M1, M3);
        // g = 4
        MN_SHA1_GROUP(E0, E1, M0, 0);
        M1 = _mm_sha1msg2_epu32(M1, M0);
        M3 = _mm_sha1msg1_epu32(M3, M0);
        M2 = _mm_xor_si128(M2, M0);
        // g = 5
        MN_SHA1_GROUP(E1, E0, M1, 1);
        M2 = _mm_sha1msg2_epu32(M2, M1);
        M0 = _mm_sha1msg1_epu32(M0, M1);
        M3 = _mm_xor_si128(M3, M1);
        // g = 6
        MN_SHA1_GROUP(E0, E1, M2, 1);
        M3 = _mm_sha1msg2_epu32(M3, M2);
        M1 = _mm_sha1msg1_epu32(M1, M2);
        M0 = _mm_xor_si128(M0, M2);
        // g = 7
        MN_SHA1_GROUP(E1, E0, M3, 1);
        M0 = _mm_sha1msg2_epu32(M0, M3);
        M2 = _mm_sha1msg1_epu32(M2, M3);
        M1 = _mm_xor_si128(M1, M3);
        // g = 8
        MN_SHA1_GROUP(E0, E1, M0, 1);
        M1 = _mm_sha1msg2_epu32(M1, M0);
        M3 = _mm_sha1msg1_epu32(M3, M0);
        M2 = _mm_xor_si128(M2, M0);
        // g = 9
        MN_SHA1_GROUP(E1, E0, M1, 1);
        M2 = _mm_sha1msg2_epu32(M2, M1);
        M0 = _mm_sha1msg1_epu32(M0, M1);
        M3 = _mm_xor_si128(M3, M1);
        // g = 10
        MN_SHA1_GROUP(E0, E1, M2, 2);
        M3 = _mm_sha1msg2_epu32(M3, M2);
        M1 = _mm_sha1msg1_epu32(M1, M2);
        M0 = _mm_xor_si128(M0, M2);
        // g = 11
        MN_SHA1_GROUP(E1, E0, M3, 2);
        M0 = _mm_sha1msg2_epu32(M0, M3);
        M2 = _mm_sha1msg1_epu32(M2, M3);
        M1 = _mm_xor_si128(M1, M3);
        // g = 12
        MN_SHA1_GROUP(E0, E1, M0, 2);
        M1 = _mm_sha1msg2_epu32(M1, M0);
        M3 = _mm_sha1msg1_epu32(M3, M0);
        M2 = _mm_xor_si128(M2, M0);
        // g = 13
        MN_SHA1_GROUP(E1, E0, M1, 2);
        M2 = _mm_sha1msg2_epu32(M2, M1);
        M0 = _mm_sha1msg1_epu32(M0, M1);
        M3 = _mm_xor_si128(M3, M1);
        // g = 14
        MN_SHA1_GROUP(E0, E1, M2, 2);
        M3 = _mm_sha1msg2_epu32(M3, M2);
        M1 = _mm_sha1msg1_epu32(M1, M2);
        M0 = _mm_xor_si128(M0, M2);
        // g = 15
        MN_SHA1_GROUP(E1, E0, M3, 3);
        M0 = _mm_sha1msg2_epu32(M0, M3);
        M2 = _mm_sha1msg1_epu32(M2, M3);
        M1 = _mm_xor_si128(M1, M3);
        // g = 16
        MN_SHA1_GROUP(E0, E1, M0, 3);
        M1 = _mm_sha1msg2_epu32(M1, M0);
        M3 = _mm_sha1msg1_epu32(M3, M0);
        M2 = _mm_xor_si128(M2, M0);
        // g = 17
        MN_SHA1_GROUP(E1, E0, M1, 3);
        M2 = _mm_sha1msg2_epu32(M2, M1);
        M3 = _mm_xor_si128(M3, M1);
        // g = 18
        MN_SHA1_GROUP(E0, E1, M2, 3);
        M3 = _mm_sha1msg2_epu32(M3, M2);
        // g = 19
        MN_SHA1_GROUP(E1, E0, M3, 3);

        E0 = _mm_sha1nexte_epu32(E0, E0_SAVE);
        ABCD = _mm_add_epi32(ABCD, ABCD_SAVE);
    }

    ABCD = _mm_shuffle_epi32(ABCD, 0x1B);
    _mm_storeu_si128(reinterpret_cast<__m128i*>(state), ABCD);
    state[4] = static_cast<u32>(_mm_extract_epi32(E0, 3));
}

#undef MN_SHA1_GROUP
#undef MN_SHA1_GROUP_FIRST

// ---------------------------------------------------------------------------
// SHA-256
//
// STATE0 = ABEF, STATE1 = CDGH (the layout sha256rnds2 expects).
// ---------------------------------------------------------------------------

alignas(16) static const u32 kSha256K[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};

// Rounds 4g..4g+3 with message vector W (= W[g]).
#define MN_SHA256_ROUNDS(g, W)                                                                     \
    MSG = _mm_add_epi32(W, _mm_load_si128(reinterpret_cast<const __m128i*>(&kSha256K[4 * (g)]))); \
    STATE1 = _mm_sha256rnds2_epu32(STATE1, STATE0, MSG);                                           \
    MSG = _mm_shuffle_epi32(MSG, 0x0E);                                                            \
    STATE0 = _mm_sha256rnds2_epu32(STATE0, STATE1, MSG)

// W[g+1] += alignr(W[g], W[g-1], 4); W[g+1] = msg2(W[g+1], W[g])   (g in 3..14)
#define MN_SHA256_MSG2(Wnext, Wg, Wprev)              \
    TMP = _mm_alignr_epi8(Wg, Wprev, 4);              \
    Wnext = _mm_add_epi32(Wnext, TMP);                \
    Wnext = _mm_sha256msg2_epu32(Wnext, Wg)

MN_SHANI_TARGET
void sha256_blocks_shani(u32 state[8], const u8* data, size_t nblocks) {
    const __m128i MASK = _mm_set_epi64x(0x0c0d0e0f08090a0bLL, 0x0405060700010203LL);

    __m128i TMP = _mm_loadu_si128(reinterpret_cast<const __m128i*>(&state[0]));
    __m128i STATE1 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(&state[4]));
    TMP = _mm_shuffle_epi32(TMP, 0xB1);           // CDAB
    STATE1 = _mm_shuffle_epi32(STATE1, 0x1B);     // EFGH
    __m128i STATE0 = _mm_alignr_epi8(TMP, STATE1, 8);  // ABEF
    STATE1 = _mm_blend_epi16(STATE1, TMP, 0xF0);  // CDGH

    for (size_t blk = 0; blk < nblocks; ++blk, data += 64) {
        const __m128i ABEF_SAVE = STATE0;
        const __m128i CDGH_SAVE = STATE1;
        __m128i MSG;

        __m128i M0 = _mm_shuffle_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(data + 0)), MASK);
        __m128i M1 = _mm_shuffle_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(data + 16)), MASK);
        __m128i M2 = _mm_shuffle_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(data + 32)), MASK);
        __m128i M3 = _mm_shuffle_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(data + 48)), MASK);

        // g = 0
        MN_SHA256_ROUNDS(0, M0);
        // g = 1
        MN_SHA256_ROUNDS(1, M1);
        M0 = _mm_sha256msg1_epu32(M0, M1);
        // g = 2
        MN_SHA256_ROUNDS(2, M2);
        M1 = _mm_sha256msg1_epu32(M1, M2);
        // g = 3
        MN_SHA256_ROUNDS(3, M3);
        MN_SHA256_MSG2(M0, M3, M2);
        M2 = _mm_sha256msg1_epu32(M2, M3);
        // g = 4
        MN_SHA256_ROUNDS(4, M0);
        MN_SHA256_MSG2(M1, M0, M3);
        M3 = _mm_sha256msg1_epu32(M3, M0);
        // g = 5
        MN_SHA256_ROUNDS(5, M1);
        MN_SHA256_MSG2(M2, M1, M0);
        M0 = _mm_sha256msg1_epu32(M0, M1);
        // g = 6
        MN_SHA256_ROUNDS(6, M2);
        MN_SHA256_MSG2(M3, M2, M1);
        M1 = _mm_sha256msg1_epu32(M1, M2);
        // g = 7
        MN_SHA256_ROUNDS(7, M3);
        MN_SHA256_MSG2(M0, M3, M2);
        M2 = _mm_sha256msg1_epu32(M2, M3);
        // g = 8
        MN_SHA256_ROUNDS(8, M0);
        MN_SHA256_MSG2(M1, M0, M3);
        M3 = _mm_sha256msg1_epu32(M3, M0);
        // g = 9
        MN_SHA256_ROUNDS(9, M1);
        MN_SHA256_MSG2(M2, M1, M0);
        M0 = _mm_sha256msg1_epu32(M0, M1);
        // g = 10
        MN_SHA256_ROUNDS(10, M2);
        MN_SHA256_MSG2(M3, M2, M1);
        M1 = _mm_sha256msg1_epu32(M1, M2);
        // g = 11
        MN_SHA256_ROUNDS(11, M3);
        MN_SHA256_MSG2(M0, M3, M2);
        M2 = _mm_sha256msg1_epu32(M2, M3);
        // g = 12
        MN_SHA256_ROUNDS(12, M0);
        MN_SHA256_MSG2(M1, M0, M3);
        M3 = _mm_sha256msg1_epu32(M3, M0);
        // g = 13
        MN_SHA256_ROUNDS(13, M1);
        MN_SHA256_MSG2(M2, M1, M0);
        // g = 14
        MN_SHA256_ROUNDS(14, M2);
        MN_SHA256_MSG2(M3, M2, M1);
        // g = 15
        MN_SHA256_ROUNDS(15, M3);

        STATE0 = _mm_add_epi32(STATE0, ABEF_SAVE);
        STATE1 = _mm_add_epi32(STATE1, CDGH_SAVE);
    }

    TMP = _mm_shuffle_epi32(STATE0, 0x1B);        // FEBA
    STATE1 = _mm_shuffle_epi32(STATE1, 0xB1);     // DCHG
    STATE0 = _mm_blend_epi16(TMP, STATE1, 0xF0);  // DCBA
    STATE1 = _mm_alignr_epi8(STATE1, TMP, 8);     // HGFE
    _mm_storeu_si128(reinterpret_cast<__m128i*>(&state[0]), STATE0);
    _mm_storeu_si128(reinterpret_cast<__m128i*>(&state[4]), STATE1);
}

#undef MN_SHA256_ROUNDS
#undef MN_SHA256_MSG2
#undef MN_SHANI_TARGET

}  // namespace mn::crypto::detail

#endif  // x86-64
