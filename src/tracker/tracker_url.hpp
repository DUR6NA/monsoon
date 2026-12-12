// Tracker URL helpers shared by the tracker manager and the tracker pool:
// protocol detection, validation and the canonical form used for
// de-duplication.
#pragma once

#include <optional>
#include <string>
#include <string_view>

#include "base/url.hpp"
#include "tracker/types.hpp"

namespace mn::tracker {

// Protocol by scheme. ws/wss (WebTorrent) and anything else is `unsupported`.
Protocol protocol_of(std::string_view url);

// Parses and validates a tracker URL: a known-shaped scheme, a syntactically
// valid host, a port for udp://, no whitespace or control characters.
// Returns nullopt for garbage.
std::optional<Url> parse_tracker_url(std::string_view url);

// Canonical form used to detect duplicates: lowercase scheme and host, default
// ports (80/443) removed, fragment removed, trailing slashes removed, and
// udp:// URLs without a path get "/announce". The query string (passkeys) is
// kept verbatim. Returns nullopt when parse_tracker_url() fails.
//   "HTTP://Tracker.Example.org:80/announce/"  -> "http://tracker.example.org/announce"
//   "udp://Open.Tracker:1337"                  -> "udp://open.tracker:1337/announce"
std::optional<std::string> normalize_tracker_url(std::string_view url);

// BEP 41 URL data for a udp:// tracker: path and query ("/announce?k=v").
std::string udp_url_data(const Url& u);

// Heuristic for "this URL carries no per-user secret": no user info, no query
// string, and a path of exactly "/announce". Used before a tracker learned from
// one torrent may be suggested for another.
bool looks_public_tracker_url(std::string_view normalized_url);

}  // namespace mn::tracker
