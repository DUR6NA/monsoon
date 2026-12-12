#include "base/url.hpp"

#include <charconv>

#include "base/strings.hpp"

namespace mn {

static u16 default_port(std::string_view scheme) {
    if (scheme == "http" || scheme == "ws") return 80;
    if (scheme == "https" || scheme == "wss") return 443;
    return 0;
}

std::optional<Url> Url::parse(std::string_view s) {
    Url u;
    s = trim(s);
    auto colon = s.find("://");
    if (colon == std::string_view::npos || colon == 0) return std::nullopt;
    u.scheme = to_lower(s.substr(0, colon));
    for (char c : u.scheme)
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '+' || c == '-' || c == '.')) return std::nullopt;
    std::string_view rest = s.substr(colon + 3);

    if (auto hash = rest.find('#'); hash != std::string_view::npos) {
        u.fragment = std::string(rest.substr(hash + 1));
        rest = rest.substr(0, hash);
    }
    size_t auth_end = rest.find_first_of("/?");
    std::string_view authority = rest.substr(0, auth_end);
    std::string_view path_query = auth_end == std::string_view::npos ? std::string_view{} : rest.substr(auth_end);

    if (auto at = authority.rfind('@'); at != std::string_view::npos) {
        std::string_view userinfo = authority.substr(0, at);
        authority = authority.substr(at + 1);
        if (auto c = userinfo.find(':'); c != std::string_view::npos) {
            u.user = std::string(userinfo.substr(0, c));
            u.password = std::string(userinfo.substr(c + 1));
        } else {
            u.user = std::string(userinfo);
        }
    }

    std::string_view host, port;
    if (!authority.empty() && authority[0] == '[') {
        auto close = authority.find(']');
        if (close == std::string_view::npos) return std::nullopt;
        host = authority.substr(1, close - 1);
        std::string_view after = authority.substr(close + 1);
        if (!after.empty()) {
            if (after[0] != ':') return std::nullopt;
            port = after.substr(1);
        }
    } else {
        auto c = authority.rfind(':');
        if (c != std::string_view::npos) {
            host = authority.substr(0, c);
            port = authority.substr(c + 1);
        } else {
            host = authority;
        }
    }
    if (host.empty()) return std::nullopt;
    u.host = to_lower(host);
    if (!port.empty()) {
        unsigned p = 0;
        auto r = std::from_chars(port.data(), port.data() + port.size(), p);
        if (r.ec != std::errc() || r.ptr != port.data() + port.size() || p > 65535) return std::nullopt;
        u.port = static_cast<u16>(p);
        u.explicit_port = true;
    } else {
        u.port = default_port(u.scheme);
    }

    if (auto q = path_query.find('?'); q != std::string_view::npos) {
        u.path = std::string(path_query.substr(0, q));
        u.query = std::string(path_query.substr(q + 1));
    } else {
        u.path = std::string(path_query);
    }
    if (u.path.empty()) u.path = "/";
    return u;
}

std::string Url::host_header() const {
    std::string h = host_is_ipv6() ? "[" + host + "]" : host;
    if (explicit_port && port != default_port(scheme)) h += ":" + std::to_string(port);
    return h;
}

std::string Url::target() const { return query.empty() ? path : path + "?" + query; }

std::string Url::to_string() const {
    std::string s = scheme + "://";
    if (!user.empty()) {
        s += user;
        if (!password.empty()) s += ":" + password;
        s += "@";
    }
    s += host_is_ipv6() ? "[" + host + "]" : host;
    if (explicit_port) s += ":" + std::to_string(port);
    s += target();
    if (!fragment.empty()) s += "#" + fragment;
    return s;
}

std::optional<Url> Url::resolve(std::string_view ref) const {
    ref = trim(ref);
    if (ref.find("://") != std::string_view::npos) return parse(ref);
    Url u = *this;
    u.fragment.clear();
    if (starts_with(ref, "//")) return parse(scheme + ":" + std::string(ref));
    std::string_view ref_path = ref, ref_query;
    if (auto q = ref.find('?'); q != std::string_view::npos) {
        ref_path = ref.substr(0, q);
        ref_query = ref.substr(q + 1);
    }
    if (ref_path.empty()) {
        u.query = std::string(ref_query);
        return u;
    }
    if (ref_path[0] == '/') {
        u.path = std::string(ref_path);
    } else {
        auto slash = u.path.rfind('/');
        u.path = (slash == std::string::npos ? std::string("/") : u.path.substr(0, slash + 1)) + std::string(ref_path);
    }
    u.query = std::string(ref_query);
    return u;
}

}  // namespace mn
