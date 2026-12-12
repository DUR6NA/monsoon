#include "dht/peer_store.hpp"

#include <algorithm>

#include "base/random.hpp"

namespace mn::dht {

bool PeerStore::announce(const Hash20& info_hash, const Endpoint& peer, bool seed, TimePoint now) {
    auto it = torrents_.find(info_hash);
    if (it == torrents_.end()) {
        if (limits_.max_torrents == 0 || limits_.max_peers_per_torrent == 0) return false;
        if (total_peers_ >= limits_.max_total_peers) return false;
        if (torrents_.size() >= limits_.max_torrents) {
            // Make room by dropping the least popular torrent, as libtorrent does.
            auto victim = torrents_.begin();
            for (auto t = torrents_.begin(); t != torrents_.end(); ++t)
                if (t->second.peers.size() < victim->second.peers.size()) victim = t;
            total_peers_ -= victim->second.peers.size();
            torrents_.erase(victim);
        }
        it = torrents_.emplace(info_hash, Torrent{}).first;
    }
    Torrent& t = it->second;
    for (Peer& p : t.peers) {
        if (p.ep.addr == peer.addr) {
            if (p.ep.port != peer.port || p.seed != seed) t.filters_valid = false;
            p.ep.port = peer.port;
            p.seed = seed;
            p.added = now;
            return true;
        }
    }
    t.filters_valid = false;
    if (t.peers.size() >= limits_.max_peers_per_torrent) {
        // Full: the newest announce replaces the oldest entry.
        auto oldest = std::min_element(t.peers.begin(), t.peers.end(),
                                       [](const Peer& a, const Peer& b) { return a.added < b.added; });
        *oldest = Peer{peer, now, seed};
        return true;
    }
    if (total_peers_ >= limits_.max_total_peers) {
        if (t.peers.empty()) torrents_.erase(it);
        return false;
    }
    t.peers.push_back(Peer{peer, now, seed});
    ++total_peers_;
    return true;
}

std::vector<Endpoint> PeerStore::get(const Hash20& info_hash, size_t max, bool noseed) const {
    std::vector<Endpoint> out;
    auto it = torrents_.find(info_hash);
    if (it == torrents_.end() || max == 0) return out;
    std::vector<const Peer*> pool;
    pool.reserve(it->second.peers.size());
    for (const Peer& p : it->second.peers)
        if (!noseed || !p.seed) pool.push_back(&p);
    if (pool.size() > max) {
        // Partial Fisher-Yates: a uniform random sample of `max` peers.
        for (size_t i = 0; i < max; ++i) {
            const size_t j = static_cast<size_t>(random_range(i, pool.size() - 1));
            std::swap(pool[i], pool[j]);
        }
        pool.resize(max);
    }
    out.reserve(pool.size());
    for (const Peer* p : pool) out.push_back(p->ep);
    return out;
}

bool PeerStore::scrape(const Hash20& info_hash, ScrapeBloom& seeds, ScrapeBloom& downloaders) {
    auto it = torrents_.find(info_hash);
    if (it == torrents_.end()) return false;
    Torrent& t = it->second;
    if (!t.filters_valid) {
        t.seeds.clear();
        t.downloaders.clear();
        for (const Peer& p : t.peers) (p.seed ? t.seeds : t.downloaders).insert(p.ep.addr);
        t.filters_valid = true;
    }
    seeds = t.seeds;
    downloaders = t.downloaders;
    return true;
}

void PeerStore::expire(TimePoint now) {
    for (auto it = torrents_.begin(); it != torrents_.end();) {
        auto& peers = it->second.peers;
        const size_t before = peers.size();
        std::erase_if(peers, [&](const Peer& p) { return now - p.added >= limits_.peer_ttl; });
        if (peers.size() != before) {
            it->second.filters_valid = false;
            total_peers_ -= before - peers.size();
        }
        it = peers.empty() ? torrents_.erase(it) : std::next(it);
    }
}

}  // namespace mn::dht
