#include "engine/ip_filter.hpp"

#include <algorithm>
#include <optional>

#include "base/strings.hpp"

namespace mn::engine {

namespace {
std::pair<u64, u64> to128(const IpAddress& a) {
    const auto& b = a.bytes();
    u64 hi = 0, lo = 0;
    for (int i = 0; i < 8; ++i) hi = (hi << 8) | b[i];
    for (int i = 8; i < 16; ++i) lo = (lo << 8) | b[i];
    return {hi, lo};
}

// Accepts zero-padded dotted quads like "001.002.003.004" that eMule lists use.
std::optional<IpAddress> parse_lenient(std::string_view s) {
    s = trim(s);
    if (s.find(':') != std::string_view::npos) return IpAddress::parse(s);
    auto parts = split(s, '.', false);
    if (parts.size() != 4) return std::nullopt;
    u8 o[4];
    for (int i = 0; i < 4; ++i) {
        auto v = parse_uint(parts[static_cast<size_t>(i)]);
        if (!v || *v > 255) return std::nullopt;
        o[i] = static_cast<u8>(*v);
    }
    return IpAddress::v4(o[0], o[1], o[2], o[3]);
}

bool parse_cidr(std::string_view s, IpAddress& first, IpAddress& last) {
    auto slash = s.find('/');
    auto addr = parse_lenient(s.substr(0, slash));
    auto bits = parse_uint(s.substr(slash + 1));
    if (!addr || !bits) return false;
    unsigned max = addr->is_v4() ? 32 : 128;
    if (*bits > max) return false;
    auto b = addr->bytes();
    auto lo = b, hi = b;
    size_t n = addr->is_v4() ? 4 : 16;
    for (size_t i = 0; i < n; ++i) {
        int keep = static_cast<int>(*bits) - static_cast<int>(i * 8);
        u8 mask = keep >= 8 ? 0xFF : keep <= 0 ? 0x00 : static_cast<u8>(0xFF << (8 - keep));
        lo[i] = b[i] & mask;
        hi[i] = static_cast<u8>(b[i] | ~mask);
    }
    if (addr->is_v4()) {
        first = IpAddress::v4(lo[0], lo[1], lo[2], lo[3]);
        last = IpAddress::v4(hi[0], hi[1], hi[2], hi[3]);
    } else {
        first = IpAddress::v6(lo);
        last = IpAddress::v6(hi);
    }
    return true;
}
}  // namespace

void IpFilter::add_range(const IpAddress& a, const IpAddress& b) {
    IpAddress first = a.unmapped(), last = b.unmapped();
    if (first.family() != last.family()) return;
    if (last < first) std::swap(first, last);
    if (first.is_v4()) v4_.emplace_back(first.v4_host_order(), last.v4_host_order());
    else v6_.emplace_back(to128(first), to128(last));
    dirty_ = true;
}

size_t IpFilter::load(std::string_view text) {
    size_t added = 0;
    for (std::string_view line : split(text, '\n')) {
        line = trim(line);
        if (line.empty() || line[0] == '#' || starts_with(line, "//")) continue;
        IpAddress first, last;
        // eMule: "first - last , level , description" (level >= 127 means allowed)
        if (auto comma = line.find(','); comma != std::string_view::npos && line.find(" - ") != std::string_view::npos) {
            auto parts = split(line, ',', false);
            if (parts.size() >= 2) {
                auto level = parse_int(parts[1]);
                if (level && *level >= 127) continue;
            }
            auto range = parts[0];
            auto dash = range.find('-');
            auto a = parse_lenient(range.substr(0, dash)), b = parse_lenient(range.substr(dash + 1));
            if (a && b) {
                add_range(*a, *b);
                ++added;
            }
            continue;
        }
        // PeerGuardian: "description:first-last" (the description may contain ':').
        if (auto colon = line.rfind(':'); colon != std::string_view::npos && line.find('-', colon) != std::string_view::npos &&
                                          line.find('.', colon) != std::string_view::npos) {
            auto range = line.substr(colon + 1);
            auto dash = range.find('-');
            auto a = parse_lenient(range.substr(0, dash)), b = parse_lenient(range.substr(dash + 1));
            if (a && b) {
                add_range(*a, *b);
                ++added;
            }
            continue;
        }
        if (line.find('/') != std::string_view::npos) {
            if (parse_cidr(line, first, last)) {
                add_range(first, last);
                ++added;
            }
            continue;
        }
        if (auto dash = line.find('-'); dash != std::string_view::npos) {
            auto a = parse_lenient(line.substr(0, dash)), b = parse_lenient(line.substr(dash + 1));
            if (a && b) {
                add_range(*a, *b);
                ++added;
            }
            continue;
        }
        if (auto a = parse_lenient(line)) {
            add_range(*a, *a);
            ++added;
        }
    }
    finalize();
    return added;
}

void IpFilter::clear() {
    v4_.clear();
    v6_.clear();
}

void IpFilter::finalize() {
    auto merge = [](auto& v, auto next) {
        std::sort(v.begin(), v.end());
        size_t out = 0;
        for (size_t i = 0; i < v.size(); ++i) {
            if (out > 0 && (v[i].first <= v[out - 1].second || v[i].first == next(v[out - 1].second))) {
                v[out - 1].second = std::max(v[out - 1].second, v[i].second);
            } else {
                v[out++] = v[i];
            }
        }
        v.resize(out);
    };
    merge(v4_, [](u32 x) { return x == UINT32_MAX ? x : x + 1; });
    merge(v6_, [](U128 x) {
        if (x.second != UINT64_MAX) return U128{x.first, x.second + 1};
        return x.first == UINT64_MAX ? x : U128{x.first + 1, 0};
    });
    dirty_ = false;
}

bool IpFilter::blocked(const IpAddress& addr) const {
    if (dirty_) const_cast<IpFilter*>(this)->finalize();
    IpAddress a = addr.unmapped();
    if (a.is_v4()) {
        u32 x = a.v4_host_order();
        auto it = std::upper_bound(v4_.begin(), v4_.end(), x, [](u32 v, const auto& r) { return v < r.first; });
        return it != v4_.begin() && x <= std::prev(it)->second;
    }
    U128 x = to128(a);
    auto it = std::upper_bound(v6_.begin(), v6_.end(), x, [](const U128& v, const auto& r) { return v < r.first; });
    return it != v6_.begin() && x <= std::prev(it)->second;
}

}  // namespace mn::engine
