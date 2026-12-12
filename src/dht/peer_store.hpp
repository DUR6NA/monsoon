// Peers announced to this node (announce_peer), served back in get_peers
// responses, with BEP 33 scrape filters. Bounded in every dimension.
#pragma once

#include <unordered_map>
#include <vector>

#include "base/endpoint.hpp"
#include "base/hash.hpp"
#include "dht/bloom.hpp"

namespace mn::dht {

struct PeerStoreLimits {
    size_t max_torrents = 2000;
    size_t max_peers_per_torrent = 500;
    size_t max_total_peers = 50000;
    Duration peer_ttl = std::chrono::minutes(30);
};

class PeerStore {
public:
    explicit PeerStore(PeerStoreLimits limits = {}) : limits_(limits) {}

    // Records (or refreshes) `peer` for `info_hash`. One entry per IP address
    // per torrent: a re-announce from the same IP replaces the port. Returns
    // false if the store is full and the announce was dropped.
    bool announce(const Hash20& info_hash, const Endpoint& peer, bool seed, TimePoint now);

    // Up to `max` peers, a random sample when more are stored. With `noseed`
    // seeds are left out (BEP 33).
    std::vector<Endpoint> get(const Hash20& info_hash, size_t max, bool noseed) const;
    bool contains(const Hash20& info_hash) const { return torrents_.count(info_hash) != 0; }

    // BEP 33 bloom filters of the stored seeds and downloaders; false if the
    // torrent is not stored. Filters are cached until the peer set changes.
    bool scrape(const Hash20& info_hash, ScrapeBloom& seeds, ScrapeBloom& downloaders);

    void expire(TimePoint now);  // drops peers older than peer_ttl

    size_t torrent_count() const { return torrents_.size(); }
    size_t peer_count() const { return total_peers_; }

private:
    struct Peer {
        Endpoint ep;
        TimePoint added{};
        bool seed = false;
    };
    struct Torrent {
        std::vector<Peer> peers;
        bool filters_valid = false;
        ScrapeBloom seeds;
        ScrapeBloom downloaders;
    };
    PeerStoreLimits limits_;
    std::unordered_map<Hash20, Torrent> torrents_;
    size_t total_peers_ = 0;
};

}  // namespace mn::dht
