// Internal: block-function dispatch shared by sha1.cpp / sha256.cpp and the
// hardware-accelerated implementations. Each function processes `nblocks`
// consecutive 64-byte blocks.
#pragma once

#include "base/types.hpp"

namespace mn::crypto::detail {

using Sha1Blocks = void (*)(u32 state[5], const u8* data, size_t nblocks);
using Sha256Blocks = void (*)(u32 state[8], const u8* data, size_t nblocks);

void sha1_blocks_portable(u32 state[5], const u8* data, size_t nblocks);
void sha256_blocks_portable(u32 state[8], const u8* data, size_t nblocks);

struct ShaImpl {
    Sha1Blocks sha1;
    const char* sha1_name;
    Sha256Blocks sha256;
    const char* sha256_name;
};
// Selected once (thread-safe static init) from CPU feature detection.
const ShaImpl& sha_impl();

}  // namespace mn::crypto::detail
