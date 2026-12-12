#include "dht/node_id.hpp"

#include <bit>
#include <cmath>

#include "base/random.hpp"
#include "dht/crc32c.hpp"

namespace mn::dht {

int compare_distance(const NodeId& a, const NodeId& b, const NodeId& target) {
    for (size_t i = 0; i < NodeId::size(); ++i) {
        const u8 da = static_cast<u8>(a.bytes[i] ^ target.bytes[i]);
        const u8 db = static_cast<u8>(b.bytes[i] ^ target.bytes[i]);
        if (da != db) return da < db ? -1 : 1;
    }
    return 0;
}

int common_prefix_bits(const NodeId& a, const NodeId& b) {
    for (size_t i = 0; i < NodeId::size(); ++i) {
        const u8 x = static_cast<u8>(a.bytes[i] ^ b.bytes[i]);
        if (x) return static_cast<int>(i) * 8 + std::countl_zero(x);
    }
    return 160;
}

double normalized_distance(const NodeId& a, const NodeId& b) {
    u64 top = 0;
    for (size_t i = 0; i < 8; ++i) top = (top << 8) | static_cast<u8>(a.bytes[i] ^ b.bytes[i]);
    return std::ldexp(static_cast<double>(top), -64);
}

NodeId random_node_id() {
    NodeId id;
    random_bytes(MutByteSpan(id.bytes.data(), id.bytes.size()));
    return id;
}

NodeId random_id_with_prefix(const NodeId& base, int prefix_bits, bool flip_next_bit) {
    NodeId id = random_node_id();
    if (prefix_bits < 0) prefix_bits = 0;
    if (prefix_bits > 160) prefix_bits = 160;
    const size_t full = static_cast<size_t>(prefix_bits) / 8;
    const int rem = prefix_bits % 8;
    for (size_t i = 0; i < full; ++i) id.bytes[i] = base.bytes[i];
    if (full < NodeId::size()) {
        if (rem) {
            const u8 mask = static_cast<u8>(0xFFu << (8 - rem));
            id.bytes[full] = static_cast<u8>((base.bytes[full] & mask) | (id.bytes[full] & ~mask & 0xFFu));
        }
        if (flip_next_bit) {
            const u8 bit = static_cast<u8>(0x80u >> rem);
            id.bytes[full] = static_cast<u8>((id.bytes[full] & ~bit & 0xFFu) | (~base.bytes[full] & bit & 0xFFu));
        }
    }
    return id;
}

// ---- BEP 42 ---------------------------------------------------------------

namespace {
u32 bep42_crc(const IpAddress& addr, u8 r) {
    static constexpr u8 kMask4[4] = {0x03, 0x0f, 0x3f, 0xff};
    static constexpr u8 kMask6[8] = {0x01, 0x03, 0x07, 0x0f, 0x1f, 0x3f, 0x7f, 0xff};
    const IpAddress ip = addr.unmapped();
    const size_t n = ip.is_v4() ? 4 : 8;
    const u8* mask = ip.is_v4() ? kMask4 : kMask6;
    u8 buf[8];
    for (size_t i = 0; i < n; ++i) buf[i] = static_cast<u8>(ip.bytes()[i] & mask[i]);
    buf[0] = static_cast<u8>(buf[0] | ((r & 0x7u) << 5));
    return crc32c(ByteSpan(buf, n));
}
}  // namespace

NodeId bep42_node_id(const IpAddress& ip, u8 rand_byte, const NodeId& fill) {
    const u32 crc = bep42_crc(ip, static_cast<u8>(rand_byte & 0x7u));
    NodeId id = fill;
    id.bytes[0] = static_cast<u8>(crc >> 24);
    id.bytes[1] = static_cast<u8>(crc >> 16);
    id.bytes[2] = static_cast<u8>(((crc >> 8) & 0xF8u) | (fill.bytes[2] & 0x7u));
    id.bytes[19] = rand_byte;
    return id;
}

NodeId bep42_node_id(const IpAddress& ip) {
    const NodeId fill = random_node_id();
    return bep42_node_id(ip, fill.bytes[19], fill);
}

bool bep42_id_matches(const NodeId& id, const IpAddress& ip) {
    const u32 crc = bep42_crc(ip, static_cast<u8>(id.bytes[19] & 0x7u));
    return id.bytes[0] == static_cast<u8>(crc >> 24) && id.bytes[1] == static_cast<u8>(crc >> 16) &&
           (id.bytes[2] & 0xF8u) == ((crc >> 8) & 0xF8u);
}

bool bep42_exempt(const IpAddress& ip) {
    // BEP 42 exempts 10/8, 172.16/12, 192.168/16, 169.254/16 and 127/8; we
    // treat every non-global address (ULA, link-local, CGNAT, ...) the same.
    return !ip.unmapped().is_global();
}

// ---- address helpers --------------------------------------------------------

u64 ip_prefix_key(const IpAddress& addr) {
    const IpAddress ip = addr.unmapped();
    const auto& b = ip.bytes();
    if (ip.is_v4()) return (u64{1} << 63) | (u64(b[0]) << 16) | (u64(b[1]) << 8) | u64(b[2]);
    u64 k = 0;
    for (size_t i = 0; i < 8; ++i) k = (k << 8) | b[i];
    return k;
}

bool usable_endpoint(const Endpoint& ep, IpAddress::Family f) {
    const IpAddress& a = ep.addr;
    if (a.family() != f || ep.port == 0) return false;
    if (a.is_unspecified() || a.is_multicast()) return false;
    if (a.is_v4()) {
        const auto& b = a.bytes();
        if (b[0] == 0 || (b[0] == 255 && b[1] == 255 && b[2] == 255 && b[3] == 255)) return false;
    } else if (a.is_v4_mapped()) {
        return false;  // IPv6 DHT nodes must have real IPv6 addresses
    }
    return true;
}

}  // namespace mn::dht
