// The set of known peers for one torrent (from trackers, DHT, PEX, LSD,
// incoming connections and resume data) and the choice of whom to connect to
// next. Remembers failures with exponential backoff, bans bad peers, and
// orders candidates by source quality and BEP 40 canonical priority.
#pragma once

#include <optional>
#include <unordered_map>
#include <vector>

#include "base/endpoint.hpp"
#include "base/types.hpp"

namespace mn::engine {

enum class PeerSource : u8 {
    tracker = 1 << 0,
    dht = 1 << 1,
    pex = 1 << 2,
    lsd = 1 << 3,
    incoming = 1 << 4,
    resume = 1 << 5,
    magnet = 1 << 6,  // x.pe
};

enum class FailReason : u8 { timeout, refused, reset, handshake, encryption, protocol, other };

struct PeerEntry {
    Endpoint ep;
    u8 sources = 0;
    bool seed = false;
    bool connectable = true;      // assumed until proven otherwise
    bool utp = false;             // advertised uTP support (PEX flag) or worked before
    bool prefers_encryption = false;
    bool banned = false;
    bool connected = false;
    bool connecting = false;      // an attempt is in flight (see eligible())
    bool ever_connected = false;
    int failcount = 0;
    int hashfails = 0;
    FailReason last_fail = FailReason::other;
    TimePoint last_attempt{};
    TimePoint last_seen{};
    u32 priority = 0;             // BEP 40: higher connects first
};

struct PeerListLimits {
    size_t max_peers = 4000;
    int max_failcount = 6;        // drop after this many consecutive failures
};

class PeerList {
public:
    explicit PeerList(PeerListLimits limits = {}) : limits_(limits) {}

    // Our external address (for BEP 40 priorities and self-detection).
    void set_self(const std::optional<IpAddress>& external, u16 listen_port);
    void set_seeding(bool seeding) { seeding_ = seeding; }

    // Adds or updates a peer. Returns true if it was new.
    bool add(const Endpoint& ep, PeerSource source, TimePoint now, bool seed = false, bool utp = false,
             bool prefers_enc = false, bool connectable = true);
    void remove(const Endpoint& ep);
    PeerEntry* find(const Endpoint& ep);

    // Best peer to try next, or nullopt. Marks nothing; call mark_attempt().
    std::optional<Endpoint> next_candidate(TimePoint now) const;
    int count_candidates(TimePoint now) const;

    void mark_attempt(const Endpoint& ep, TimePoint now);
    void mark_connected(const Endpoint& ep, TimePoint now);
    void mark_failed(const Endpoint& ep, FailReason why, TimePoint now);
    void mark_disconnected(const Endpoint& ep, TimePoint now, bool was_useful);
    void mark_hashfail(const Endpoint& ep);  // bans after repeated failures
    void ban(const Endpoint& ep);

    size_t size() const { return peers_.size(); }
    size_t banned() const;
    std::vector<Endpoint> good_peers(size_t max) const;  // for resume data and PEX
    // Counts of peers learned from each source (a peer may count for several).
    int from(PeerSource s) const;

    static u32 canonical_priority(const Endpoint& a, const Endpoint& b);

private:
    bool eligible(const PeerEntry& p, TimePoint now) const;
    Duration backoff(const PeerEntry& p) const;
    void evict_one();
    PeerListLimits limits_;
    std::unordered_map<Endpoint, PeerEntry> peers_;
    std::optional<IpAddress> self_;
    u16 self_port_ = 0;
    bool seeding_ = false;
};

}  // namespace mn::engine
