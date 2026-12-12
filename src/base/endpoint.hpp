// IP addresses and endpoints (address + port), including BitTorrent's compact
// binary forms (4+2 bytes for IPv4, 16+2 bytes for IPv6, network byte order).
#pragma once

#include <array>
#include <compare>
#include <optional>
#include <string>
#include <string_view>

#include "base/types.hpp"

namespace mn {

class IpAddress {
public:
    enum class Family : u8 { v4, v6 };

    IpAddress() = default;  // 0.0.0.0
    static IpAddress v4(u32 host_order);
    static IpAddress v4(u8 a, u8 b, u8 c, u8 d);
    static IpAddress v6(const std::array<u8, 16>& bytes);
    static IpAddress any_v4() { return {}; }
    static IpAddress any_v6();
    static IpAddress loopback_v4() { return v4(127, 0, 0, 1); }
    static IpAddress loopback_v6();
    // Accepts dotted IPv4, RFC 5952 IPv6 (with optional [brackets] and %zone,
    // which is stripped). Returns nullopt for anything else.
    static std::optional<IpAddress> parse(std::string_view s);

    Family family() const { return family_; }
    bool is_v4() const { return family_ == Family::v4; }
    bool is_v6() const { return family_ == Family::v6; }
    u32 v4_host_order() const;            // only valid for v4
    const std::array<u8, 16>& bytes() const { return bytes_; }  // v4 uses bytes_[0..3]
    ByteSpan span() const { return {bytes_.data(), is_v4() ? size_t{4} : size_t{16}}; }

    bool is_unspecified() const;
    bool is_loopback() const;
    bool is_private() const;     // RFC 1918 / RFC 4193 (ULA) / CGNAT 100.64/10
    bool is_link_local() const;  // 169.254/16, fe80::/10
    bool is_multicast() const;
    bool is_v4_mapped() const;   // ::ffff:a.b.c.d
    IpAddress unmapped() const;  // v4-mapped v6 -> v4, otherwise itself
    // A publicly routable unicast address (not private/loopback/link-local/etc).
    bool is_global() const;

    std::string to_string() const;

    auto operator<=>(const IpAddress& o) const = default;
    bool operator==(const IpAddress& o) const = default;

private:
    Family family_ = Family::v4;
    std::array<u8, 16> bytes_{};
};

struct Endpoint {
    IpAddress addr;
    u16 port = 0;

    Endpoint() = default;
    Endpoint(IpAddress a, u16 p) : addr(a), port(p) {}

    // "1.2.3.4:6881", "[2001:db8::1]:6881"
    static std::optional<Endpoint> parse(std::string_view s);
    std::string to_string() const;

    bool is_v4() const { return addr.is_v4(); }
    bool is_v6() const { return addr.is_v6(); }

    // Compact form: 6 bytes (v4) or 18 bytes (v6).
    size_t compact_size() const { return addr.is_v4() ? 6 : 18; }
    void append_compact(Bytes& out) const;
    void append_compact(std::string& out) const;
    static std::optional<Endpoint> from_compact_v4(ByteSpan six_bytes);
    static std::optional<Endpoint> from_compact_v6(ByteSpan eighteen_bytes);
    // Parses a concatenation of compact entries ("peers"/"peers6" strings).
    static std::vector<Endpoint> parse_compact_list(ByteSpan data, IpAddress::Family family);

    auto operator<=>(const Endpoint& o) const = default;
    bool operator==(const Endpoint& o) const = default;
};

}  // namespace mn

template <>
struct std::hash<mn::IpAddress> {
    size_t operator()(const mn::IpAddress& a) const noexcept;
};
template <>
struct std::hash<mn::Endpoint> {
    size_t operator()(const mn::Endpoint& e) const noexcept;
};
