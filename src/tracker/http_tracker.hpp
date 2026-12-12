// HTTP(S) tracker codec: BEP 3 announce, BEP 23 compact peers, BEP 7 IPv6
// (peers6, ipv4=/ipv6=), BEP 24 external ip, BEP 31 retry in, BEP 48 scrape.
// Pure functions: building URLs and parsing response bodies. The HTTP request
// itself is made by the engine (see TrackerIo).
#pragma once

#include <optional>
#include <span>
#include <string>
#include <string_view>

#include "base/error.hpp"
#include "tracker/types.hpp"

namespace mn::tracker {

// Largest response body we accept. Real responses are a few KB.
inline constexpr size_t kMaxTrackerResponse = 4u << 20;

// Builds the announce URL. A query string already present in `announce_url`
// (private trackers put passkeys there) is preserved and our parameters are
// appended after it; a #fragment is dropped. info_hash and peer_id are
// percent-encoded byte-for-byte.
std::string build_announce_url(std::string_view announce_url, const AnnounceRequest& req);

// Parses a bencoded announce response. Returns an error only when the body is
// not a bencoded dictionary (HTML error page, truncated body...). A tracker
// refusal ("failure reason") is a successful parse with out.failure_reason set.
Error parse_announce_response(ByteSpan body, AnnounceResponse& out);

// BEP 48: the scrape URL is the announce URL with the last path component's
// leading "announce" replaced by "scrape" ("/x/announce.php?pk=1" ->
// "/x/scrape.php?pk=1"). nullopt when the tracker cannot support scrape.
std::optional<std::string> scrape_url_from_announce(std::string_view announce_url);

// Appends one info_hash= parameter per hash to a scrape URL (existing query
// preserved).
std::string build_scrape_url(std::string_view scrape_url, std::span<const Hash20> hashes);

// Parses a bencoded scrape response ("files" dictionary keyed by the binary
// 20-byte info-hash; 40-character hex keys from broken trackers are accepted
// too). A "failure reason" is reported in out.failure_reason.
Error parse_scrape_response(ByteSpan body, ScrapeResponse& out);

// Plain-language description of an HTTP status, e.g.
// "Tracker returned HTTP 503 (Service Unavailable)".
std::string describe_http_status(int status);

}  // namespace mn::tracker
