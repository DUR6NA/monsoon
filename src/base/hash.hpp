// Fixed-size digests (SHA-1 = 20 bytes, SHA-256 = 32 bytes) and info-hash identity.
#pragma once

#include <array>
#include <compare>
#include <cstring>
#include <functional>
#include <optional>
#include <string>
#include <string_view>

#include "base/types.hpp"

namespace mn {

template <size_t N>
struct Digest {
    std::array<u8, N> bytes{};

    static constexpr size_t size() { return N; }
    u8* data() { return bytes.data(); }
    const u8* data() const { return bytes.data(); }
    ByteSpan span() const { return {bytes.data(), N}; }
    std::string_view view() const { return {reinterpret_cast<const char*>(bytes.data()), N}; }

    bool is_zero() const {
        for (u8 b : bytes)
            if (b) return false;
        return true;
    }
    static Digest from_span(ByteSpan s) {  // s.size() must be >= N
        Digest d;
        std::memcpy(d.bytes.data(), s.data(), N);
        return d;
    }
    static std::optional<Digest> from_hex(std::string_view hex);
    std::string hex() const;

    auto operator<=>(const Digest&) const = default;
    bool operator==(const Digest&) const = default;

    Digest operator^(const Digest& o) const {
        Digest r;
        for (size_t i = 0; i < N; ++i) r.bytes[i] = bytes[i] ^ o.bytes[i];
        return r;
    }
};

using Hash20 = Digest<20>;  // SHA-1: v1 info-hash, peer id, DHT node id
using Hash32 = Digest<32>;  // SHA-256: v2 info-hash, merkle nodes

// A torrent is identified by its v1 info-hash, its v2 info-hash, or both
// (hybrid). `id()` is the canonical 20-byte key used inside Monsoon: the v1
// hash when present, otherwise the v2 hash truncated to 20 bytes (as used on
// the wire and in the DHT for v2-only torrents).
struct InfoHashes {
    std::optional<Hash20> v1;
    std::optional<Hash32> v2;

    bool has_v1() const { return v1.has_value(); }
    bool has_v2() const { return v2.has_value(); }
    bool empty() const { return !v1 && !v2; }
    Hash20 id() const {
        if (v1) return *v1;
        if (v2) return Hash20::from_span(v2->span());
        return {};
    }
    Hash20 v2_truncated() const { return v2 ? Hash20::from_span(v2->span()) : Hash20{}; }
    bool operator==(const InfoHashes&) const = default;
};

namespace detail {
std::string hex_encode_raw(const u8* p, size_t n);
bool hex_decode_raw(std::string_view hex, u8* out, size_t n);
}  // namespace detail

template <size_t N>
std::string Digest<N>::hex() const {
    return detail::hex_encode_raw(bytes.data(), N);
}
template <size_t N>
std::optional<Digest<N>> Digest<N>::from_hex(std::string_view hex) {
    Digest d;
    if (hex.size() != N * 2 || !detail::hex_decode_raw(hex, d.bytes.data(), N)) return std::nullopt;
    return d;
}

}  // namespace mn

template <size_t N>
struct std::hash<mn::Digest<N>> {
    size_t operator()(const mn::Digest<N>& d) const noexcept {
        size_t h;
        std::memcpy(&h, d.bytes.data(), sizeof(h));  // digests are uniformly distributed
        return h;
    }
};
