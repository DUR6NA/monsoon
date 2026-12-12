#include "base/encoding.hpp"

#include "base/hash.hpp"

#ifdef _WIN32
#include <windows.h>
#endif

namespace mn {

namespace {
constexpr char kHex[] = "0123456789abcdef";
int hex_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}
}  // namespace

namespace detail {
std::string hex_encode_raw(const u8* p, size_t n) {
    std::string s(n * 2, '0');
    for (size_t i = 0; i < n; ++i) {
        s[2 * i] = kHex[p[i] >> 4];
        s[2 * i + 1] = kHex[p[i] & 15];
    }
    return s;
}
bool hex_decode_raw(std::string_view hex, u8* out, size_t n) {
    if (hex.size() != n * 2) return false;
    for (size_t i = 0; i < n; ++i) {
        int hi = hex_val(hex[2 * i]), lo = hex_val(hex[2 * i + 1]);
        if (hi < 0 || lo < 0) return false;
        out[i] = static_cast<u8>(hi << 4 | lo);
    }
    return true;
}
}  // namespace detail

std::string hex_encode(ByteSpan data) { return detail::hex_encode_raw(data.data(), data.size()); }

std::optional<Bytes> hex_decode(std::string_view hex) {
    if (hex.size() % 2) return std::nullopt;
    Bytes out(hex.size() / 2);
    if (!detail::hex_decode_raw(hex, out.data(), out.size())) return std::nullopt;
    return out;
}

std::string base32_encode(ByteSpan data) {
    static constexpr char A[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZ234567";
    std::string out;
    u32 buffer = 0;
    int bits = 0;
    for (u8 b : data) {
        buffer = (buffer << 8) | b;
        bits += 8;
        while (bits >= 5) {
            out += A[(buffer >> (bits - 5)) & 31];
            bits -= 5;
        }
    }
    if (bits > 0) out += A[(buffer << (5 - bits)) & 31];
    return out;
}

std::optional<Bytes> base32_decode(std::string_view s) {
    Bytes out;
    u32 buffer = 0;
    int bits = 0;
    for (char c : s) {
        if (c == '=') break;
        int v;
        if (c >= 'A' && c <= 'Z') v = c - 'A';
        else if (c >= 'a' && c <= 'z') v = c - 'a';
        else if (c >= '2' && c <= '7') v = c - '2' + 26;
        else return std::nullopt;
        buffer = (buffer << 5) | static_cast<u32>(v);
        bits += 5;
        if (bits >= 8) {
            out.push_back(static_cast<u8>(buffer >> (bits - 8)));
            bits -= 8;
        }
    }
    return out;
}

std::string base64_encode(ByteSpan data) {
    static constexpr char A[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve((data.size() + 2) / 3 * 4);
    size_t i = 0;
    for (; i + 2 < data.size(); i += 3) {
        u32 v = (u32(data[i]) << 16) | (u32(data[i + 1]) << 8) | data[i + 2];
        out += A[v >> 18];
        out += A[(v >> 12) & 63];
        out += A[(v >> 6) & 63];
        out += A[v & 63];
    }
    if (i < data.size()) {
        u32 v = u32(data[i]) << 16;
        if (i + 1 < data.size()) v |= u32(data[i + 1]) << 8;
        out += A[v >> 18];
        out += A[(v >> 12) & 63];
        out += (i + 1 < data.size()) ? A[(v >> 6) & 63] : '=';
        out += '=';
    }
    return out;
}

std::optional<Bytes> base64_decode(std::string_view s) {
    Bytes out;
    u32 buffer = 0;
    int bits = 0;
    for (char c : s) {
        int v;
        if (c >= 'A' && c <= 'Z') v = c - 'A';
        else if (c >= 'a' && c <= 'z') v = c - 'a' + 26;
        else if (c >= '0' && c <= '9') v = c - '0' + 52;
        else if (c == '+' || c == '-') v = 62;
        else if (c == '/' || c == '_') v = 63;
        else if (c == '=') break;
        else if (c == '\r' || c == '\n' || c == ' ') continue;
        else return std::nullopt;
        buffer = (buffer << 6) | static_cast<u32>(v);
        bits += 6;
        if (bits >= 8) {
            out.push_back(static_cast<u8>(buffer >> (bits - 8)));
            bits -= 8;
        }
    }
    return out;
}

std::string url_encode(ByteSpan data) {
    std::string out;
    out.reserve(data.size() * 3);
    for (u8 c : data) {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' ||
            c == '.' || c == '_' || c == '~') {
            out += static_cast<char>(c);
        } else {
            out += '%';
            out += "0123456789ABCDEF"[c >> 4];
            out += "0123456789ABCDEF"[c & 15];
        }
    }
    return out;
}

std::string url_decode(std::string_view s, bool plus_as_space) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        char c = s[i];
        if (c == '%' && i + 2 < s.size()) {
            int hi = hex_val(s[i + 1]);
            int lo = hex_val(s[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out += static_cast<char>(hi << 4 | lo);
                i += 2;
                continue;
            }
        }
        if (c == '+' && plus_as_space) c = ' ';
        out += c;
    }
    return out;
}

char32_t utf8_next(std::string_view s, size_t& i) {
    auto byte = [&](size_t k) -> u8 { return static_cast<u8>(s[k]); };
    u8 c = byte(i);
    if (c < 0x80) {
        ++i;
        return c;
    }
    int len;
    char32_t cp;
    if ((c & 0xE0) == 0xC0) { len = 2; cp = c & 0x1F; }
    else if ((c & 0xF0) == 0xE0) { len = 3; cp = c & 0x0F; }
    else if ((c & 0xF8) == 0xF0) { len = 4; cp = c & 0x07; }
    else { ++i; return 0xFFFD; }
    if (i + len > s.size()) { ++i; return 0xFFFD; }
    for (int k = 1; k < len; ++k) {
        u8 cc = byte(i + k);
        if ((cc & 0xC0) != 0x80) { ++i; return 0xFFFD; }
        cp = (cp << 6) | (cc & 0x3F);
    }
    // Reject overlong encodings, surrogates and out-of-range values.
    if ((len == 2 && cp < 0x80) || (len == 3 && cp < 0x800) || (len == 4 && cp < 0x10000) ||
        (cp >= 0xD800 && cp <= 0xDFFF) || cp > 0x10FFFF) {
        ++i;
        return 0xFFFD;
    }
    i += len;
    return cp;
}

void utf8_append(std::string& out, char32_t cp) {
    if (cp < 0x80) out += static_cast<char>(cp);
    else if (cp < 0x800) {
        out += static_cast<char>(0xC0 | (cp >> 6));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    } else if (cp < 0x10000) {
        out += static_cast<char>(0xE0 | (cp >> 12));
        out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    } else {
        out += static_cast<char>(0xF0 | (cp >> 18));
        out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
        out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    }
}

bool utf8_valid(std::string_view s) {
    size_t i = 0;
    while (i < s.size()) {
        size_t before = i;
        char32_t cp = utf8_next(s, i);
        if (cp == 0xFFFD) {
            // Distinguish a literal U+FFFD (EF BF BD) from an error.
            if (!(i - before == 3 && static_cast<u8>(s[before]) == 0xEF)) return false;
        }
    }
    return true;
}

std::string utf8_sanitize(std::string_view s) {
    if (utf8_valid(s)) return std::string(s);
    std::string out;
    size_t i = 0;
    while (i < s.size()) utf8_append(out, utf8_next(s, i));
    return out;
}

std::u32string utf8_to_utf32(std::string_view s) {
    std::u32string out;
    size_t i = 0;
    while (i < s.size()) out += utf8_next(s, i);
    return out;
}

std::string utf32_to_utf8(std::u32string_view s) {
    std::string out;
    for (char32_t c : s) utf8_append(out, c);
    return out;
}

#ifdef _WIN32
std::wstring utf8_to_wide(std::string_view s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}
std::string wide_to_utf8(std::wstring_view w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    std::string s(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), s.data(), n, nullptr, nullptr);
    return s;
}
#endif

}  // namespace mn
