#include "base/endpoint.hpp"

#include <charconv>
#include <cstring>

namespace mn {

IpAddress IpAddress::v4(u32 h) {
    IpAddress a;
    a.family_ = Family::v4;
    a.bytes_[0] = static_cast<u8>(h >> 24);
    a.bytes_[1] = static_cast<u8>(h >> 16);
    a.bytes_[2] = static_cast<u8>(h >> 8);
    a.bytes_[3] = static_cast<u8>(h);
    return a;
}
IpAddress IpAddress::v4(u8 a, u8 b, u8 c, u8 d) {
    return v4((u32(a) << 24) | (u32(b) << 16) | (u32(c) << 8) | d);
}
IpAddress IpAddress::v6(const std::array<u8, 16>& bytes) {
    IpAddress a;
    a.family_ = Family::v6;
    a.bytes_ = bytes;
    return a;
}
IpAddress IpAddress::any_v6() { return v6({}); }
IpAddress IpAddress::loopback_v6() {
    std::array<u8, 16> b{};
    b[15] = 1;
    return v6(b);
}

u32 IpAddress::v4_host_order() const {
    return (u32(bytes_[0]) << 24) | (u32(bytes_[1]) << 16) | (u32(bytes_[2]) << 8) | bytes_[3];
}

bool IpAddress::is_unspecified() const {
    size_t n = is_v4() ? 4 : 16;
    for (size_t i = 0; i < n; ++i)
        if (bytes_[i]) return false;
    return true;
}

bool IpAddress::is_v4_mapped() const {
    if (!is_v6()) return false;
    for (int i = 0; i < 10; ++i)
        if (bytes_[i]) return false;
    return bytes_[10] == 0xff && bytes_[11] == 0xff;
}

IpAddress IpAddress::unmapped() const {
    if (!is_v4_mapped()) return *this;
    return v4(bytes_[12], bytes_[13], bytes_[14], bytes_[15]);
}

bool IpAddress::is_loopback() const {
    if (is_v4()) return bytes_[0] == 127;
    if (is_v4_mapped()) return unmapped().is_loopback();
    for (int i = 0; i < 15; ++i)
        if (bytes_[i]) return false;
    return bytes_[15] == 1;
}

bool IpAddress::is_private() const {
    if (is_v4()) {
        u8 a = bytes_[0], b = bytes_[1];
        return a == 10 || (a == 172 && (b & 0xF0) == 16) || (a == 192 && b == 168) ||
               (a == 100 && (b & 0xC0) == 64);
    }
    if (is_v4_mapped()) return unmapped().is_private();
    return (bytes_[0] & 0xFE) == 0xFC;  // fc00::/7
}

bool IpAddress::is_link_local() const {
    if (is_v4()) return bytes_[0] == 169 && bytes_[1] == 254;
    if (is_v4_mapped()) return unmapped().is_link_local();
    return bytes_[0] == 0xFE && (bytes_[1] & 0xC0) == 0x80;
}

bool IpAddress::is_multicast() const {
    if (is_v4()) return (bytes_[0] & 0xF0) == 0xE0;
    if (is_v4_mapped()) return unmapped().is_multicast();
    return bytes_[0] == 0xFF;
}

bool IpAddress::is_global() const {
    if (is_unspecified() || is_loopback() || is_private() || is_link_local() || is_multicast()) return false;
    if (is_v4()) {
        u8 a = bytes_[0];
        if (a == 0 || a >= 240) return false;  // "this network", reserved, broadcast
        return true;
    }
    if (is_v4_mapped()) return unmapped().is_global();
    // Global unicast is 2000::/3.
    return (bytes_[0] & 0xE0) == 0x20;
}

static bool parse_v4(std::string_view s, std::array<u8, 16>& out) {
    int part = 0;
    size_t i = 0;
    while (part < 4) {
        if (i >= s.size()) return false;
        unsigned v = 0;
        size_t start = i;
        while (i < s.size() && s[i] >= '0' && s[i] <= '9') {
            v = v * 10 + unsigned(s[i] - '0');
            if (v > 255 || i - start > 2) return false;
            ++i;
        }
        if (i == start) return false;
        if (i - start > 1 && s[start] == '0') return false;  // no octal-looking octets
        out[part++] = static_cast<u8>(v);
        if (part < 4) {
            if (i >= s.size() || s[i] != '.') return false;
            ++i;
        }
    }
    return i == s.size();
}

static int hexv(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static bool parse_v6(std::string_view s, std::array<u8, 16>& out) {
    u16 words[8] = {};
    int n = 0, gap = -1;
    size_t i = 0;
    if (s.size() >= 2 && s[0] == ':' && s[1] == ':') {
        gap = 0;
        i = 2;
        if (i == s.size()) {
            out = {};
            return true;
        }
    } else if (!s.empty() && s[0] == ':') {
        return false;
    }
    while (i < s.size()) {
        if (n >= 8) return false;
        // Embedded IPv4 in the last 32 bits.
        size_t next_colon = s.find(':', i);
        std::string_view tok = s.substr(i, next_colon == std::string_view::npos ? std::string_view::npos : next_colon - i);
        if (tok.find('.') != std::string_view::npos) {
            std::array<u8, 16> v4{};
            if (n > 6 || !parse_v4(tok, v4)) return false;
            words[n++] = static_cast<u16>(v4[0] << 8 | v4[1]);
            words[n++] = static_cast<u16>(v4[2] << 8 | v4[3]);
            i = s.size();
            break;
        }
        if (tok.empty() || tok.size() > 4) return false;
        unsigned v = 0;
        for (char c : tok) {
            int h = hexv(c);
            if (h < 0) return false;
            v = v << 4 | unsigned(h);
        }
        words[n++] = static_cast<u16>(v);
        i += tok.size();
        if (i == s.size()) break;
        // s[i] == ':'
        ++i;
        if (i < s.size() && s[i] == ':') {
            if (gap >= 0) return false;
            gap = n;
            ++i;
            if (i == s.size()) break;
        } else if (i == s.size()) {
            return false;  // trailing single colon
        }
    }
    if (gap >= 0) {
        if (n >= 8) return false;
        int fill = 8 - n;
        for (int k = n - 1; k >= gap; --k) words[k + fill] = words[k];
        for (int k = gap; k < gap + fill; ++k) words[k] = 0;
    } else if (n != 8) {
        return false;
    }
    for (int k = 0; k < 8; ++k) {
        out[2 * k] = static_cast<u8>(words[k] >> 8);
        out[2 * k + 1] = static_cast<u8>(words[k]);
    }
    return true;
}

std::optional<IpAddress> IpAddress::parse(std::string_view s) {
    if (s.size() >= 2 && s.front() == '[' && s.back() == ']') s = s.substr(1, s.size() - 2);
    if (auto pct = s.find('%'); pct != std::string_view::npos) s = s.substr(0, pct);
    std::array<u8, 16> b{};
    if (s.find(':') == std::string_view::npos) {
        if (!parse_v4(s, b)) return std::nullopt;
        IpAddress a;
        a.family_ = Family::v4;
        a.bytes_ = b;
        return a;
    }
    if (!parse_v6(s, b)) return std::nullopt;
    return v6(b);
}

std::string IpAddress::to_string() const {
    if (is_v4()) {
        return std::to_string(bytes_[0]) + "." + std::to_string(bytes_[1]) + "." + std::to_string(bytes_[2]) +
               "." + std::to_string(bytes_[3]);
    }
    u16 w[8];
    for (int k = 0; k < 8; ++k) w[k] = static_cast<u16>(bytes_[2 * k] << 8 | bytes_[2 * k + 1]);
    if (is_v4_mapped()) return "::ffff:" + unmapped().to_string();
    // Longest run of zero words (length >= 2) is compressed (RFC 5952).
    int best = -1, best_len = 0;
    for (int k = 0; k < 8;) {
        if (w[k] == 0) {
            int j = k;
            while (j < 8 && w[j] == 0) ++j;
            if (j - k > best_len && j - k >= 2) {
                best = k;
                best_len = j - k;
            }
            k = j;
        } else {
            ++k;
        }
    }
    std::string out;
    char buf[8];
    for (int k = 0; k < 8; ++k) {
        if (k == best) {
            out += "::";
            k += best_len - 1;
            continue;
        }
        if (!out.empty() && out.back() != ':') out += ':';
        auto r = std::to_chars(buf, buf + sizeof(buf), static_cast<unsigned>(w[k]), 16);
        out.append(buf, r.ptr);
    }
    return out;
}

std::optional<Endpoint> Endpoint::parse(std::string_view s) {
    std::string_view host, port;
    if (!s.empty() && s[0] == '[') {
        auto close = s.find(']');
        if (close == std::string_view::npos || close + 1 >= s.size() || s[close + 1] != ':') return std::nullopt;
        host = s.substr(1, close - 1);
        port = s.substr(close + 2);
    } else {
        auto colon = s.rfind(':');
        if (colon == std::string_view::npos) return std::nullopt;
        if (s.find(':') != colon) return std::nullopt;  // bare IPv6 without brackets
        host = s.substr(0, colon);
        port = s.substr(colon + 1);
    }
    auto addr = IpAddress::parse(host);
    if (!addr) return std::nullopt;
    unsigned p = 0;
    auto r = std::from_chars(port.data(), port.data() + port.size(), p);
    if (r.ec != std::errc() || r.ptr != port.data() + port.size() || p > 65535) return std::nullopt;
    return Endpoint(*addr, static_cast<u16>(p));
}

std::string Endpoint::to_string() const {
    if (addr.is_v6()) return "[" + addr.to_string() + "]:" + std::to_string(port);
    return addr.to_string() + ":" + std::to_string(port);
}

void Endpoint::append_compact(Bytes& out) const {
    auto s = addr.span();
    out.insert(out.end(), s.begin(), s.end());
    out.push_back(static_cast<u8>(port >> 8));
    out.push_back(static_cast<u8>(port));
}
void Endpoint::append_compact(std::string& out) const {
    auto s = addr.span();
    out.append(reinterpret_cast<const char*>(s.data()), s.size());
    out += static_cast<char>(port >> 8);
    out += static_cast<char>(port & 0xFF);
}

std::optional<Endpoint> Endpoint::from_compact_v4(ByteSpan b) {
    if (b.size() < 6) return std::nullopt;
    return Endpoint(IpAddress::v4(b[0], b[1], b[2], b[3]), static_cast<u16>(b[4] << 8 | b[5]));
}
std::optional<Endpoint> Endpoint::from_compact_v6(ByteSpan b) {
    if (b.size() < 18) return std::nullopt;
    std::array<u8, 16> a;
    std::memcpy(a.data(), b.data(), 16);
    return Endpoint(IpAddress::v6(a), static_cast<u16>(b[16] << 8 | b[17]));
}

std::vector<Endpoint> Endpoint::parse_compact_list(ByteSpan data, IpAddress::Family family) {
    size_t stride = family == IpAddress::Family::v4 ? 6 : 18;
    std::vector<Endpoint> out;
    out.reserve(data.size() / stride);
    for (size_t i = 0; i + stride <= data.size(); i += stride) {
        auto e = family == IpAddress::Family::v4 ? from_compact_v4(data.subspan(i, 6))
                                                 : from_compact_v6(data.subspan(i, 18));
        if (e) out.push_back(*e);
    }
    return out;
}

}  // namespace mn

size_t std::hash<mn::IpAddress>::operator()(const mn::IpAddress& a) const noexcept {
    // FNV-1a over the address bytes plus family.
    size_t h = 1469598103934665603ull;
    for (mn::u8 b : a.span()) h = (h ^ b) * 1099511628211ull;
    return h ^ static_cast<size_t>(a.family());
}
size_t std::hash<mn::Endpoint>::operator()(const mn::Endpoint& e) const noexcept {
    return std::hash<mn::IpAddress>()(e.addr) * 31 + e.port;
}
