#include "dht/bloom.hpp"

#include <bit>
#include <cmath>
#include <cstring>

#include "crypto/sha1.hpp"

namespace mn::dht {

void ScrapeBloom::insert(const IpAddress& ip) {
    const Hash20 h = crypto::sha1(ip.span());
    const u32 i1 = (u32(h.bytes[0]) | (u32(h.bytes[1]) << 8)) % kBits;
    const u32 i2 = (u32(h.bytes[2]) | (u32(h.bytes[3]) << 8)) % kBits;
    bits_[i1 / 8] = static_cast<u8>(bits_[i1 / 8] | (1u << (i1 % 8)));
    bits_[i2 / 8] = static_cast<u8>(bits_[i2 / 8] | (1u << (i2 % 8)));
}

void ScrapeBloom::merge(const ScrapeBloom& other) {
    for (size_t i = 0; i < kBytes; ++i) bits_[i] = static_cast<u8>(bits_[i] | other.bits_[i]);
}

bool ScrapeBloom::empty() const {
    for (u8 b : bits_)
        if (b) return false;
    return true;
}

size_t ScrapeBloom::zero_bits() const {
    size_t ones = 0;
    for (u8 b : bits_) ones += static_cast<size_t>(std::popcount(b));
    return kBits - ones;
}

double ScrapeBloom::estimate() const {
    size_t c = zero_bits();
    if (c == kBits) return 0.0;
    if (c == 0) c = 1;  // saturated: report the largest finite estimate
    const double m = static_cast<double>(kBits);
    return std::log(static_cast<double>(c) / m) / (2.0 * std::log(1.0 - 1.0 / m));
}

std::optional<ScrapeBloom> ScrapeBloom::from_bytes(ByteSpan data) {
    if (data.size() != kBytes) return std::nullopt;
    ScrapeBloom b;
    std::memcpy(b.bits_.data(), data.data(), kBytes);
    return b;
}

}  // namespace mn::dht
