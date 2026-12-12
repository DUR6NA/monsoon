// Text encodings: hex, base32 (RFC 4648), base64, URL percent-encoding, UTF-8 helpers.
#pragma once

#include <optional>
#include <string>
#include <string_view>

#include "base/types.hpp"

namespace mn {

std::string hex_encode(ByteSpan data);
std::optional<Bytes> hex_decode(std::string_view hex);

std::string base32_encode(ByteSpan data);  // uppercase, no padding
std::optional<Bytes> base32_decode(std::string_view s);  // case-insensitive, padding optional

std::string base64_encode(ByteSpan data);
std::optional<Bytes> base64_decode(std::string_view s);

// Percent-encodes everything except unreserved characters (A-Z a-z 0-9 - . _ ~).
// Binary-safe: used for info_hash/peer_id in tracker URLs.
std::string url_encode(ByteSpan data);
inline std::string url_encode(std::string_view s) { return url_encode(as_bytes(s)); }
// Decodes %XX sequences; `plus_as_space` also maps '+' to ' ' (query strings).
std::string url_decode(std::string_view s, bool plus_as_space = false);

// UTF-8
bool utf8_valid(std::string_view s);
// Replaces invalid sequences with U+FFFD. Torrent names are often mis-encoded.
std::string utf8_sanitize(std::string_view s);
// Decodes one code point at s[i], advancing i. Returns U+FFFD on invalid input.
char32_t utf8_next(std::string_view s, size_t& i);
void utf8_append(std::string& out, char32_t cp);
std::u32string utf8_to_utf32(std::string_view s);
std::string utf32_to_utf8(std::u32string_view s);
#ifdef _WIN32
std::wstring utf8_to_wide(std::string_view s);
std::string wide_to_utf8(std::wstring_view s);
#endif

}  // namespace mn
