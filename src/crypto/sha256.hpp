// SHA-256 (FIPS 180-4). Used for BitTorrent v2 (BEP 52): info-hashes and the
// per-file merkle trees of 16 KiB blocks. Runtime-dispatched like Sha1.
#pragma once

#include <initializer_list>

#include "base/hash.hpp"
#include "base/types.hpp"

namespace mn::crypto {

class Sha256 {
public:
    Sha256();
    void update(ByteSpan data);
    void update(std::string_view s) { update(as_bytes(s)); }
    Hash32 finish();
    void reset();

private:
    u32 h_[8];
    u8 buf_[64];
    size_t buf_len_ = 0;
    u64 total_ = 0;
};

Hash32 sha256(ByteSpan data);
inline Hash32 sha256(std::string_view s) { return sha256(as_bytes(s)); }
Hash32 sha256(std::initializer_list<ByteSpan> parts);

const char* sha256_impl_name();

}  // namespace mn::crypto
