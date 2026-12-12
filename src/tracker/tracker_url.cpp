#include "tracker/tracker_url.hpp"

#include "base/endpoint.hpp"
#include "base/strings.hpp"

namespace mn::tracker {

namespace {

bool valid_hostname(std::string_view h) {
    if (h.empty() || h.size() > 253) return false;
    if (h.front() == '.' || h.front() == '-') return false;
    size_t label = 0;
    for (char c : h) {
        bool ok = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.';
        if (!ok) return false;
        if (c == '.') {
            if (label == 0) return false;  // empty label ("a..b")
            label = 0;
        } else if (++label > 63) {
            return false;
        }
    }
    return true;
}

bool valid_url_chars(std::string_view s) {
    for (char ch : s) {
        auto c = static_cast<unsigned char>(ch);
        if (c <= 0x20 || c == 0x7f || c == '"' || c == '<' || c == '>' || c == '\\' || c == '^' ||
            c == '`' || c == '{' || c == '|' || c == '}')
            return false;
    }
    return true;
}

}  // namespace

Protocol protocol_of(std::string_view url) {
    url = trim(url);
    if (istarts_with(url, "udp://")) return Protocol::udp;
    if (istarts_with(url, "https://")) return Protocol::https;
    if (istarts_with(url, "http://")) return Protocol::http;
    return Protocol::unsupported;
}

std::optional<Url> parse_tracker_url(std::string_view url) {
    url = trim(url);
    if (url.empty() || url.size() > 2048 || !valid_url_chars(url)) return std::nullopt;
    auto u = Url::parse(url);
    if (!u) return std::nullopt;
    if (u->scheme.empty() || u->scheme.size() > 16) return std::nullopt;
    if (u->host_is_ipv6()) {
        auto ip = IpAddress::parse(u->host);
        if (!ip || !ip->is_v6()) return std::nullopt;
    } else if (!valid_hostname(u->host)) {
        return std::nullopt;
    }
    if (u->scheme == "udp" && u->port == 0) return std::nullopt;
    if (u->explicit_port && u->port == 0) return std::nullopt;
    return u;
}

std::optional<std::string> normalize_tracker_url(std::string_view url) {
    auto u = parse_tracker_url(url);
    if (!u) return std::nullopt;
    const std::string& s = u->scheme;
    if (((s == "http" || s == "ws") && u->port == 80) || ((s == "https" || s == "wss") && u->port == 443))
        u->explicit_port = false;
    if (s == "udp") u->explicit_port = true;
    std::string path = u->path;
    while (path.size() > 1 && path.back() == '/') path.pop_back();
    if (s == "udp" && (path.empty() || path == "/")) path = "/announce";
    if (path.empty()) path = "/";
    u->path = path;
    u->fragment.clear();
    return u->to_string();
}

std::string udp_url_data(const Url& u) {
    std::string d = u.path;
    if (!u.query.empty()) {
        d += '?';
        d += u.query;
    }
    return d;
}

bool looks_public_tracker_url(std::string_view normalized_url) {
    auto u = Url::parse(normalized_url);
    if (!u) return false;
    return u->user.empty() && u->password.empty() && u->query.empty() && u->path == "/announce";
}

}  // namespace mn::tracker
