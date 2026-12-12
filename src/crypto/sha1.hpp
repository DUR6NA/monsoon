// SHA-1 (FIPS 180-4). Used for v1 piece hashes and info-hashes, DHT tokens and
// MSE key derivation. The block function is dispatched at runtime to the
// fastest available implementation (SHA-NI on x86-64, SHA1 extensions on ARMv8,
// portable C++ otherwise).
#pragma once

#include <initializer_list>

#include "base/hash.hpp"
#include "base/types.hpp"

namespace mn::crypto {

class Sha1 {
public:
    Sha1();
    void update(ByteSpan data);
    void update(std::string_view s) { update(as_bytes(s)); }
    Hash20 finish();  // the object must be reset() before reuse
    void reset();

private:
    u32 h_[5];
    u8 buf_[64];
    size_t buf_len_ = 0;
    u64 total_ = 0;
};

Hash20 sha1(ByteSpan data);
inline Hash20 sha1(std::string_view s) { return sha1(as_bytes(s)); }
Hash20 sha1(std::initializer_list<ByteSpan> parts);

// Name of the implementation selected at runtime ("sha-ni", "armv8", "portable").
const char* sha1_impl_name();

}  // namespace mn::crypto
