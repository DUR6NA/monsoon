// String utilities and human-readable formatting.
#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "base/types.hpp"

namespace mn {

std::string_view trim(std::string_view s);
std::string to_lower(std::string_view s);
bool iequals(std::string_view a, std::string_view b);
inline bool starts_with(std::string_view s, std::string_view p) { return s.substr(0, p.size()) == p; }
inline bool ends_with(std::string_view s, std::string_view p) {
    return s.size() >= p.size() && s.substr(s.size() - p.size()) == p;
}
bool istarts_with(std::string_view s, std::string_view p);
bool icontains(std::string_view haystack, std::string_view needle);
std::vector<std::string_view> split(std::string_view s, char sep, bool skip_empty = true);
std::string join(const std::vector<std::string>& parts, std::string_view sep);
void replace_all(std::string& s, std::string_view from, std::string_view to);

std::optional<i64> parse_int(std::string_view s);
std::optional<u64> parse_uint(std::string_view s);
std::optional<double> parse_double(std::string_view s);

// "0 B", "512 B", "1.4 KB", "23.0 MB", "1.21 GB" (binary units, shown with SI-style labels
// the way users expect: KB = 1024 B).
std::string format_bytes(u64 bytes);
// "0 B/s", "843 KB/s", "12.3 MB/s"
std::string format_rate(double bytes_per_sec);
// "now", "12s", "4m 05s", "3h 12m", "2d 4h", "∞" for negative/huge values
std::string format_duration(i64 seconds);
// "0.53", "12.0", "∞"
std::string format_ratio(double r);
// "42%", "99.9%" (never shows 100% until done)
std::string format_percent(double fraction, bool done);

}  // namespace mn
