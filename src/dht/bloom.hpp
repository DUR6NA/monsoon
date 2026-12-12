// BEP 33 scrape bloom filters ("BFsd" = seeds, "BFpe" = downloaders).
#pragma once

#include <array>
#include <optional>

#include "base/endpoint.hpp"

namespace mn::dht {

// 2048-bit bloom filter with k = 2, keyed by SHA-1 of the peer's IP address
// (4 bytes for IPv4, 16 for IPv6). Filters from several nodes are merged with
// a bitwise OR, and the number of distinct addresses is estimated from the
// number of zero bits.
class ScrapeBloom {
public:
    static constexpr size_t kBytes = 256;
    static constexpr size_t kBits = kBytes * 8;

    void insert(const IpAddress& ip);
    void merge(const ScrapeBloom& other);
    void clear() { bits_.fill(0); }
    bool empty() const;
    size_t zero_bits() const;
    // Estimated number of distinct inserted addresses:
    //   ln(c / m) / (k * ln(1 - 1/m)),  c = zero bits, m = 2048, k = 2.
    double estimate() const;

    ByteSpan span() const { return {bits_.data(), bits_.size()}; }
    // Exactly kBytes bytes, otherwise nullopt.
    static std::optional<ScrapeBloom> from_bytes(ByteSpan data);

    bool operator==(const ScrapeBloom&) const = default;

private:
    std::array<u8, kBytes> bits_{};
};

}  // namespace mn::dht
