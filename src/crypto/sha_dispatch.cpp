#include "crypto/sha_dispatch.hpp"

#include <cstdlib>
#include <cstring>

namespace mn::crypto::detail {

#if defined(__x86_64__) || defined(_M_X64)
#define MN_SHA_HAVE_X86 1
bool sha_x86_supported();
void sha1_blocks_shani(u32 state[5], const u8* data, size_t nblocks);
void sha256_blocks_shani(u32 state[8], const u8* data, size_t nblocks);
#endif

#if defined(__aarch64__) || defined(_M_ARM64)
#define MN_SHA_HAVE_ARM 1
bool sha1_arm_supported();
bool sha256_arm_supported();
void sha1_blocks_armv8(u32 state[5], const u8* data, size_t nblocks);
void sha256_blocks_armv8(u32 state[8], const u8* data, size_t nblocks);
#endif

namespace {

// MONSOON_SHA=portable forces the portable code (diagnostics / bug reports).
bool hardware_disabled() {
#if defined(_MSC_VER)
    char* v = nullptr;
    size_t n = 0;
    if (_dupenv_s(&v, &n, "MONSOON_SHA") != 0 || v == nullptr) return false;
    bool off = std::strcmp(v, "portable") == 0;
    std::free(v);
    return off;
#else
    const char* v = std::getenv("MONSOON_SHA");
    return v != nullptr && std::strcmp(v, "portable") == 0;
#endif
}

struct Candidates {
    ShaImpl list[3];
    size_t count = 0;
};

// Every implementation usable on this CPU, best first; the portable code is
// always last. Hardware variants may differ per algorithm (e.g. an ARM core
// with SHA-1 but without SHA-2), so each entry pairs the best available choice
// for each algorithm at that tier.
Candidates detect() {
    Candidates c;
    const ShaImpl portable{sha1_blocks_portable, "portable", sha256_blocks_portable, "portable"};
#if defined(MN_SHA_HAVE_X86)
    if (sha_x86_supported()) c.list[c.count++] = ShaImpl{sha1_blocks_shani, "sha-ni", sha256_blocks_shani, "sha-ni"};
#endif
#if defined(MN_SHA_HAVE_ARM)
    {
        const bool s1 = sha1_arm_supported();
        const bool s2 = sha256_arm_supported();
        if (s1 || s2) {
            ShaImpl i = portable;
            if (s1) {
                i.sha1 = sha1_blocks_armv8;
                i.sha1_name = "armv8";
            }
            if (s2) {
                i.sha256 = sha256_blocks_armv8;
                i.sha256_name = "armv8";
            }
            c.list[c.count++] = i;
        }
    }
#endif
    c.list[c.count++] = portable;
    return c;
}

const Candidates& candidates() {
    static const Candidates c = detect();
    return c;
}

}  // namespace

// Test hook (declared by tests/crypto): all implementations available on this
// CPU, the portable one last. Not part of the public API.
const ShaImpl* sha_impl_candidates(size_t* count) {
    const Candidates& c = candidates();
    *count = c.count;
    return c.list;
}

const ShaImpl& sha_impl() {
    static const ShaImpl impl = [] {
        const Candidates& c = candidates();
        return hardware_disabled() ? c.list[c.count - 1] : c.list[0];
    }();
    return impl;
}

}  // namespace mn::crypto::detail
