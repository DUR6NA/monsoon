#include "base/strings.hpp"

#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstdlib>

namespace mn {

std::string_view trim(std::string_view s) {
    size_t b = 0, e = s.size();
    while (b < e && (s[b] == ' ' || s[b] == '\t' || s[b] == '\r' || s[b] == '\n')) ++b;
    while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t' || s[e - 1] == '\r' || s[e - 1] == '\n')) --e;
    return s.substr(b, e - b);
}

static char lower(char c) { return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c; }

std::string to_lower(std::string_view s) {
    std::string out(s);
    for (char& c : out) c = lower(c);
    return out;
}

bool iequals(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i)
        if (lower(a[i]) != lower(b[i])) return false;
    return true;
}

bool istarts_with(std::string_view s, std::string_view p) { return s.size() >= p.size() && iequals(s.substr(0, p.size()), p); }

bool icontains(std::string_view h, std::string_view n) {
    if (n.empty()) return true;
    if (n.size() > h.size()) return false;
    for (size_t i = 0; i + n.size() <= h.size(); ++i)
        if (iequals(h.substr(i, n.size()), n)) return true;
    return false;
}

std::vector<std::string_view> split(std::string_view s, char sep, bool skip_empty) {
    std::vector<std::string_view> out;
    size_t start = 0;
    while (start <= s.size()) {
        size_t e = s.find(sep, start);
        if (e == std::string_view::npos) e = s.size();
        std::string_view part = s.substr(start, e - start);
        if (!skip_empty || !part.empty()) out.push_back(part);
        start = e + 1;
    }
    return out;
}

std::string join(const std::vector<std::string>& parts, std::string_view sep) {
    std::string out;
    for (size_t i = 0; i < parts.size(); ++i) {
        if (i) out += sep;
        out += parts[i];
    }
    return out;
}

void replace_all(std::string& s, std::string_view from, std::string_view to) {
    if (from.empty()) return;
    size_t pos = 0;
    while ((pos = s.find(from, pos)) != std::string::npos) {
        s.replace(pos, from.size(), to);
        pos += to.size();
    }
}

std::optional<i64> parse_int(std::string_view s) {
    s = trim(s);
    i64 v = 0;
    auto r = std::from_chars(s.data(), s.data() + s.size(), v);
    if (r.ec != std::errc() || r.ptr != s.data() + s.size()) return std::nullopt;
    return v;
}
std::optional<u64> parse_uint(std::string_view s) {
    s = trim(s);
    u64 v = 0;
    auto r = std::from_chars(s.data(), s.data() + s.size(), v);
    if (r.ec != std::errc() || r.ptr != s.data() + s.size()) return std::nullopt;
    return v;
}
std::optional<double> parse_double(std::string_view s) {
    s = trim(s);
    if (s.empty()) return std::nullopt;
    std::string tmp(s);
    char* end = nullptr;
    double v = std::strtod(tmp.c_str(), &end);
    if (end != tmp.c_str() + tmp.size()) return std::nullopt;
    return v;
}

std::string format_bytes(u64 bytes) {
    static const char* units[] = {"B", "KB", "MB", "GB", "TB", "PB"};
    if (bytes < 1024) return std::to_string(bytes) + " B";
    double v = static_cast<double>(bytes);
    int u = 0;
    while (v >= 1024.0 && u < 5) {
        v /= 1024.0;
        ++u;
    }
    char buf[32];
    if (v >= 100) std::snprintf(buf, sizeof(buf), "%.0f %s", v, units[u]);
    else if (v >= 10) std::snprintf(buf, sizeof(buf), "%.1f %s", v, units[u]);
    else std::snprintf(buf, sizeof(buf), "%.2f %s", v, units[u]);
    return buf;
}

std::string format_rate(double bps) {
    if (bps < 1) return "0 B/s";
    if (bps < 1024) return std::to_string(static_cast<int>(bps)) + " B/s";
    static const char* units[] = {"KB/s", "MB/s", "GB/s"};
    double v = bps / 1024.0;
    int u = 0;
    while (v >= 1024.0 && u < 2) {
        v /= 1024.0;
        ++u;
    }
    char buf[32];
    if (v >= 100) std::snprintf(buf, sizeof(buf), "%.0f %s", v, units[u]);
    else std::snprintf(buf, sizeof(buf), "%.1f %s", v, units[u]);
    return buf;
}

std::string format_duration(i64 s) {
    if (s < 0 || s > 100LL * 86400 * 365) return "\xE2\x88\x9E";  // infinity sign
    if (s == 0) return "now";
    char buf[32];
    if (s < 60) std::snprintf(buf, sizeof(buf), "%llds", static_cast<long long>(s));
    else if (s < 3600) std::snprintf(buf, sizeof(buf), "%lldm %02llds", static_cast<long long>(s / 60), static_cast<long long>(s % 60));
    else if (s < 86400) std::snprintf(buf, sizeof(buf), "%lldh %02lldm", static_cast<long long>(s / 3600), static_cast<long long>((s % 3600) / 60));
    else std::snprintf(buf, sizeof(buf), "%lldd %lldh", static_cast<long long>(s / 86400), static_cast<long long>((s % 86400) / 3600));
    return buf;
}

std::string format_ratio(double r) {
    if (!std::isfinite(r) || r > 9999) return "\xE2\x88\x9E";
    char buf[32];
    std::snprintf(buf, sizeof(buf), r < 10 ? "%.2f" : "%.1f", r);
    return buf;
}

std::string format_percent(double f, bool done) {
    if (done) return "100%";
    double p = f * 100.0;
    if (p > 99.9) p = 99.9;
    if (p < 0) p = 0;
    char buf[16];
    if ((p < 10 && p > 0) || p >= 99) std::snprintf(buf, sizeof(buf), "%.1f%%", p);
    else std::snprintf(buf, sizeof(buf), "%.0f%%", std::floor(p));
    return buf;
}

}  // namespace mn
