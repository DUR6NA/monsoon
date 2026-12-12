#include "engine/magnet.hpp"

#include <algorithm>

#include "base/encoding.hpp"
#include "base/strings.hpp"

namespace mn::engine {

namespace {

std::optional<Hash20> parse_btih(std::string_view v) {
    if (v.size() == 40) return Hash20::from_hex(v);
    if (v.size() == 32) {
        auto b = base32_decode(v);
        if (b && b->size() == 20) return Hash20::from_span(*b);
    }
    return std::nullopt;
}

std::optional<Hash32> parse_btmh(std::string_view v) {
    // multihash: 0x12 (sha2-256) 0x20 (32 bytes) + digest, hex encoded.
    if (v.size() != 68 || !istarts_with(v, "1220")) return std::nullopt;
    return Hash32::from_hex(v.substr(4));
}

void add_unique(std::vector<std::string>& v, std::string s) {
    if (s.empty()) return;
    if (std::find(v.begin(), v.end(), s) == v.end()) v.push_back(std::move(s));
}

}  // namespace

bool looks_like_magnet(std::string_view text) {
    text = trim(text);
    if (istarts_with(text, "magnet:?")) return true;
    if (text.size() == 40 && Hash20::from_hex(text)) return true;
    if (text.size() == 32) {
        auto b = base32_decode(text);
        return b && b->size() == 20;
    }
    return false;
}

std::optional<MagnetLink> MagnetLink::parse(std::string_view uri, std::string* error) {
    auto fail = [&](const char* why) -> std::optional<MagnetLink> {
        if (error) *error = why;
        return std::nullopt;
    };
    uri = trim(uri);
    MagnetLink m;
    // Bare info-hash.
    if (!istarts_with(uri, "magnet:")) {
        if (auto h = parse_btih(uri)) {
            m.hashes.v1 = *h;
            return m;
        }
        return fail("not a magnet link");
    }
    auto q = uri.find('?');
    if (q == std::string_view::npos) return fail("magnet link has no parameters");
    std::string_view query = uri.substr(q + 1);
    if (auto hash = query.find('#'); hash != std::string_view::npos) query = query.substr(0, hash);

    for (std::string_view kv : split(query, '&')) {
        auto eq = kv.find('=');
        if (eq == std::string_view::npos) continue;
        std::string key = to_lower(kv.substr(0, eq));
        // Accept indexed keys like "tr.1" / "xt.1".
        if (auto dot = key.find('.'); dot != std::string::npos && key.substr(0, 2) != "x.") key = key.substr(0, dot);
        std::string value = url_decode(kv.substr(eq + 1), true);
        if (key == "xt") {
            if (istarts_with(value, "urn:btih:")) {
                auto h = parse_btih(std::string_view(value).substr(9));
                if (!h) return fail("invalid btih info-hash");
                m.hashes.v1 = *h;
            } else if (istarts_with(value, "urn:btmh:")) {
                auto h = parse_btmh(std::string_view(value).substr(9));
                if (!h) return fail("invalid btmh info-hash");
                m.hashes.v2 = *h;
            }
        } else if (key == "dn") {
            m.name = utf8_sanitize(value);
        } else if (key == "tr") {
            add_unique(m.trackers, std::string(trim(value)));
        } else if (key == "ws") {
            add_unique(m.web_seeds, std::string(trim(value)));
        } else if (key == "x.pe") {
            add_unique(m.peers, std::string(trim(value)));
        } else if (key == "xl") {
            if (auto n = parse_uint(value)) m.exact_length = *n;
        } else if (key == "so") {
            for (std::string_view part : split(value, ',')) {
                auto dash = part.find('-');
                if (dash == std::string_view::npos) {
                    if (auto n = parse_uint(part); n && *n < 1'000'000) m.select_only.push_back(static_cast<int>(*n));
                } else {
                    auto a = parse_uint(part.substr(0, dash)), b = parse_uint(part.substr(dash + 1));
                    if (a && b && *a <= *b && *b < 1'000'000 && *b - *a < 100'000)
                        for (u64 i = *a; i <= *b; ++i) m.select_only.push_back(static_cast<int>(i));
                }
            }
        }
    }
    if (m.hashes.empty()) return fail("magnet link has no BitTorrent info-hash (xt=urn:btih or urn:btmh)");
    std::sort(m.select_only.begin(), m.select_only.end());
    m.select_only.erase(std::unique(m.select_only.begin(), m.select_only.end()), m.select_only.end());
    return m;
}

std::string MagnetLink::to_string() const {
    std::string s = "magnet:?";
    bool first = true;
    auto add = [&](std::string_view k, const std::string& v) {
        if (!first) s += '&';
        first = false;
        s += k;
        s += '=';
        s += v;
    };
    if (hashes.v1) add("xt", "urn:btih:" + hashes.v1->hex());
    if (hashes.v2) add("xt", "urn:btmh:1220" + hashes.v2->hex());
    if (!name.empty()) add("dn", url_encode(name));
    if (exact_length) add("xl", std::to_string(*exact_length));
    for (const auto& t : trackers) add("tr", url_encode(t));
    for (const auto& w : web_seeds) add("ws", url_encode(w));
    for (const auto& p : peers) add("x.pe", p);
    if (!select_only.empty()) {
        std::string so;
        for (size_t i = 0; i < select_only.size(); ++i) {
            if (i) so += ',';
            so += std::to_string(select_only[i]);
        }
        add("so", so);
    }
    return s;
}

}  // namespace mn::engine
