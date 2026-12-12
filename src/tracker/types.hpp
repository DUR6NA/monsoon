// Types shared by the HTTP and UDP tracker codecs and the tracker manager.
#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "base/endpoint.hpp"
#include "base/hash.hpp"
#include "base/types.hpp"

namespace mn::tracker {

// Announce event. The numeric values are the ones used on the wire by the UDP
// tracker protocol (BEP 15).
enum class Event : u8 { none = 0, completed = 1, started = 2, stopped = 3 };
// "", "completed", "started", "stopped" (the HTTP `event=` values).
const char* event_name(Event e);

enum class Protocol : u8 { http, https, udp, unsupported };
const char* protocol_name(Protocol p);  // "HTTP", "HTTPS", "UDP", "unsupported"

// Everything a tracker announce carries. Used by both the HTTP and UDP codecs.
struct AnnounceRequest {
    Hash20 info_hash;
    Hash20 peer_id;
    u16 port = 0;
    u64 uploaded = 0;
    u64 downloaded = 0;
    u64 left = 0;
    u64 corrupt = 0;      // bytes discarded because of hash failures
    u64 redundant = 0;    // bytes received that we already had
    Event event = Event::none;
    i32 numwant = -1;     // -1: tracker default
    u32 key = 0;          // stable per torrent and session; lets the tracker recognise us across IP changes
    std::string tracker_id;  // "tracker id" from a previous response (HTTP only)
    bool compact = true;
    bool no_peer_id = true;
    bool supportcrypto = false;       // we accept encrypted connections
    bool requirecrypto = false;       // we only accept encrypted connections
    bool report_corrupt_redundant = true;  // HTTP: send corrupt= and redundant=
    std::optional<IpAddress> ipv4;    // BEP 7: our own addresses when known (HTTP only)
    std::optional<IpAddress> ipv6;
};

struct AnnounceResponse {
    // Non-empty when the tracker refused the announce ("failure reason" over
    // HTTP, the error action over UDP). Already sanitised for display.
    std::string failure_reason;
    std::string warning_message;
    // BEP 31 "retry in": minutes until the client may retry; -1 means "never".
    std::optional<i64> retry_in_minutes;
    i64 interval = 0;      // seconds; 0 = not given
    i64 min_interval = 0;  // seconds; 0 = not given
    i64 complete = -1;     // seeds, -1 = unknown
    i64 incomplete = -1;   // leechers
    i64 downloaded = -1;   // completed downloads ("snatches")
    std::vector<Endpoint> peers;  // IPv4 and IPv6, already filtered for obviously bogus entries
    std::string tracker_id;
    std::optional<IpAddress> external_ip;  // BEP 24

    bool failed() const { return !failure_reason.empty(); }
};

struct ScrapeEntry {
    Hash20 info_hash;
    i64 complete = -1;
    i64 incomplete = -1;
    i64 downloaded = -1;
};

struct ScrapeResponse {
    std::string failure_reason;  // sanitised
    std::vector<ScrapeEntry> files;
    i64 min_request_interval = 0;  // seconds; from "flags" (HTTP only)

    bool failed() const { return !failure_reason.empty(); }

    const ScrapeEntry* find(const Hash20& ih) const {
        for (const auto& f : files)
            if (f.info_hash == ih) return &f;
        return nullptr;
    }
};

// Makes text that came from a remote party safe to show in the UI: valid
// UTF-8, no control characters, collapsed whitespace, at most `max_len` bytes.
std::string sanitize_remote_text(std::string_view s, size_t max_len = 400);

// Upper bound on peers taken from a single response. A tracker answering
// numwant=200 legitimately sends at most a few hundred; this guards memory
// against hostile responses.
inline constexpr size_t kMaxPeersPerResponse = 4096;

// True for peer endpoints worth handing to the engine (non-zero port, unicast,
// not unspecified).
bool plausible_peer(const Endpoint& e);

}  // namespace mn::tracker
