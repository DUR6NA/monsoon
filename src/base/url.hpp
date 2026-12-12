// Minimal URL parsing for http(s)://, udp:// tracker and web-seed URLs.
#pragma once

#include <optional>
#include <string>
#include <string_view>

#include "base/types.hpp"

namespace mn {

struct Url {
    std::string scheme;      // lowercase: "http", "https", "udp", "ws", ...
    std::string user;
    std::string password;
    std::string host;        // without brackets for IPv6 literals; lowercase
    u16 port = 0;            // explicit or scheme default (80/443); 0 if unknown
    bool explicit_port = false;
    std::string path;        // starts with "/" (defaults to "/"), still percent-encoded
    std::string query;       // without leading '?', may be empty
    std::string fragment;    // without '#'

    static std::optional<Url> parse(std::string_view s);

    bool host_is_ipv6() const { return host.find(':') != std::string::npos; }
    // "host:port" for Host headers (port omitted when it is the default).
    std::string host_header() const;
    // path + "?" + query
    std::string target() const;
    std::string to_string() const;
    // Resolves a (possibly relative) Location header against this URL.
    std::optional<Url> resolve(std::string_view reference) const;
};

}  // namespace mn
