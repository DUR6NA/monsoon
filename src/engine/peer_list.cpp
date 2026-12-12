#include "engine/peer_list.hpp"

#include <algorithm>
#include <array>
#include <tuple>

namespace mn::engine {

namespace {

u32 crc32c(const u8* data, size_t n) {
    static const auto table = [] {
        std::array<u32, 256> t{};
        for (u32 i = 0; i < 256; ++i) {
            u32 c = i;
            for (int k = 0; k < 8; ++k) c = (c & 1) ? (c >> 1) ^ 0x82F63B78u : c >> 1;
            t[i] = c;
        }
        return t;
    }();
    u32 crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < n; ++i) crc = table[(crc ^ data[i]) & 0xFF] ^ (crc >> 8);
    return ~crc;
}

int source_rank(u8 sources) {
    // Peers that proved reachable or that others vouch for come first.
    if (sources & static_cast<u8>(PeerSource::resume)) return 6;
    if (sources & static_cast<u8>(PeerSource::lsd)) return 5;
    if (sources & static_cast<u8>(PeerSource::pex)) return 4;
    if (sources & static_cast<u8>(PeerSource::tracker)) return 3;
    if (sources & static_cast<u8>(PeerSource::magnet)) return 3;
    if (sources & static_cast<u8>(PeerSource::dht)) return 2;
    return 1;  // incoming-only peers may not accept connections
}

}  // namespace

u32 PeerList::canonical_priority(const Endpoint& a, const Endpoint& b) {
    // BEP 40: if same IP, use ports; otherwise mask IPs depending on how close
    // they are, sort, and crc32c the concatenation.
    if (a.addr == b.addr) {
        u16 lo = std::min(a.port, b.port), hi = std::max(a.port, b.port);
        u8 buf[4] = {static_cast<u8>(lo >> 8), static_cast<u8>(lo), static_cast<u8>(hi >> 8), static_cast<u8>(hi)};
        return crc32c(buf, 4);
    }
    if (a.addr.is_v4() && b.addr.is_v4()) {
        u32 x = a.addr.v4_host_order(), y = b.addr.v4_host_order();
        u32 mask = 0xFFFF5555u;
        if ((x & 0xFFFF0000u) == (y & 0xFFFF0000u)) mask = 0xFFFFFF55u;
        if ((x & 0xFFFFFF00u) == (y & 0xFFFFFF00u)) mask = 0xFFFFFFFFu;
        x &= mask;
        y &= mask;
        if (x > y) std::swap(x, y);
        u8 buf[8] = {static_cast<u8>(x >> 24), static_cast<u8>(x >> 16), static_cast<u8>(x >> 8), static_cast<u8>(x),
                     static_cast<u8>(y >> 24), static_cast<u8>(y >> 16), static_cast<u8>(y >> 8), static_cast<u8>(y)};
        return crc32c(buf, 8);
    }
    // IPv6 (or mixed): mask to /48-ish granularity like libtorrent.
    std::array<u8, 16> x = a.addr.bytes(), y = b.addr.bytes();
    for (int i = 6; i < 16; ++i) {
        x[i] &= 0x55;
        y[i] &= 0x55;
    }
    if (y < x) std::swap(x, y);
    u8 buf[32];
    std::copy(x.begin(), x.end(), buf);
    std::copy(y.begin(), y.end(), buf + 16);
    return crc32c(buf, 32);
}

void PeerList::set_self(const std::optional<IpAddress>& external, u16 listen_port) {
    self_ = external;
    self_port_ = listen_port;
    if (!self_) return;
    Endpoint me(*self_, listen_port);
    for (auto& [ep, p] : peers_) p.priority = canonical_priority(me, ep);
    peers_.erase(me);
}

bool PeerList::add(const Endpoint& ep, PeerSource source, TimePoint now, bool seed, bool utp, bool prefers_enc,
                   bool connectable) {
    if (ep.port == 0 || ep.addr.is_unspecified() || ep.addr.is_multicast()) return false;
    if (self_ && ep.addr == *self_ && ep.port == self_port_) return false;
    auto it = peers_.find(ep);
    if (it != peers_.end()) {
        PeerEntry& p = it->second;
        p.sources |= static_cast<u8>(source);
        p.seed = p.seed || seed;
        p.utp = p.utp || utp;
        p.prefers_encryption = p.prefers_encryption || prefers_enc;
        if (source != PeerSource::incoming) p.connectable = p.connectable || connectable;
        p.last_seen = now;
        // A fresh report from a tracker/DHT/PEX gives a failed peer another chance.
        if (source != PeerSource::incoming && p.failcount > 0) p.failcount = std::max(0, p.failcount - 1);
        return false;
    }
    if (peers_.size() >= limits_.max_peers) evict_one();
    PeerEntry p;
    p.ep = ep;
    p.sources = static_cast<u8>(source);
    p.seed = seed;
    p.utp = utp;
    p.prefers_encryption = prefers_enc;
    p.connectable = source == PeerSource::incoming ? false : connectable;
    p.last_seen = now;
    if (self_) p.priority = canonical_priority(Endpoint(*self_, self_port_), ep);
    peers_.emplace(ep, p);
    return true;
}

void PeerList::remove(const Endpoint& ep) { peers_.erase(ep); }

PeerEntry* PeerList::find(const Endpoint& ep) {
    auto it = peers_.find(ep);
    return it == peers_.end() ? nullptr : &it->second;
}

Duration PeerList::backoff(const PeerEntry& p) const {
    if (p.failcount == 0) return Duration::zero();
    // 30 s, 60 s, 2 min, 4 min, ... capped at 30 min. Refused connections back off harder.
    int shift = std::min(p.failcount - 1, 6);
    auto base = p.last_fail == FailReason::refused ? std::chrono::seconds(60) : std::chrono::seconds(30);
    return std::min<Duration>(base * (1 << shift), std::chrono::minutes(30));
}

bool PeerList::eligible(const PeerEntry& p, TimePoint now) const {
    if (p.banned || p.connected || !p.connectable) return false;
    // One attempt at a time (a lost callback can't block the peer for more than a minute).
    if (p.connecting && now - p.last_attempt < std::chrono::seconds(60)) return false;
    if (p.failcount >= limits_.max_failcount) return false;
    if (seeding_ && p.seed) return false;  // two seeds have nothing to trade
    if (p.last_attempt != TimePoint{} && now - p.last_attempt < backoff(p)) return false;
    return true;
}

std::optional<Endpoint> PeerList::next_candidate(TimePoint now) const {
    const PeerEntry* best = nullptr;
    for (const auto& [ep, p] : peers_) {
        if (!eligible(p, now)) continue;
        if (!best) {
            best = &p;
            continue;
        }
        // Order: fewer failures, then better source, then seeds when downloading,
        // then never-tried peers, then BEP 40 priority.
        auto key = [&](const PeerEntry& e) {
            return std::make_tuple(-e.failcount, source_rank(e.sources), (!seeding_ && e.seed) ? 1 : 0,
                                   e.ever_connected ? 1 : 0, e.priority);
        };
        if (key(p) > key(*best)) best = &p;
    }
    if (!best) return std::nullopt;
    return best->ep;
}

int PeerList::count_candidates(TimePoint now) const {
    int n = 0;
    for (const auto& [ep, p] : peers_)
        if (eligible(p, now)) ++n;
    return n;
}

void PeerList::mark_attempt(const Endpoint& ep, TimePoint now) {
    if (auto* p = find(ep)) {
        p->last_attempt = now;
        p->connecting = true;
    }
}

void PeerList::mark_connected(const Endpoint& ep, TimePoint now) {
    if (auto* p = find(ep)) {
        p->connected = true;
        p->connecting = false;
        p->ever_connected = true;
        p->failcount = 0;
        p->last_seen = now;
    }
}

void PeerList::mark_failed(const Endpoint& ep, FailReason why, TimePoint now) {
    if (auto* p = find(ep)) {
        p->connected = false;
        p->connecting = false;
        p->failcount++;
        p->last_fail = why;
        p->last_attempt = now;
    }
}

void PeerList::mark_disconnected(const Endpoint& ep, TimePoint now, bool was_useful) {
    if (auto* p = find(ep)) {
        p->connected = false;
        p->connecting = false;
        p->last_attempt = now;
        // Peers that gave us nothing wait a little before we retry.
        if (!was_useful) p->failcount = std::max(p->failcount, 1);
    }
}

void PeerList::mark_hashfail(const Endpoint& ep) {
    if (auto* p = find(ep)) {
        if (++p->hashfails >= 3) p->banned = true;
    }
}

void PeerList::ban(const Endpoint& ep) {
    if (auto* p = find(ep)) p->banned = true;
}

size_t PeerList::banned() const {
    return static_cast<size_t>(std::count_if(peers_.begin(), peers_.end(), [](const auto& kv) { return kv.second.banned; }));
}

std::vector<Endpoint> PeerList::good_peers(size_t max) const {
    std::vector<const PeerEntry*> v;
    for (const auto& [ep, p] : peers_)
        if (p.ever_connected && !p.banned) v.push_back(&p);
    std::sort(v.begin(), v.end(), [](const PeerEntry* a, const PeerEntry* b) { return a->last_seen > b->last_seen; });
    std::vector<Endpoint> out;
    for (size_t i = 0; i < v.size() && i < max; ++i) out.push_back(v[i]->ep);
    return out;
}

int PeerList::from(PeerSource s) const {
    int n = 0;
    for (const auto& [ep, p] : peers_)
        if (p.sources & static_cast<u8>(s)) ++n;
    return n;
}

void PeerList::evict_one() {
    // Prefer evicting peers that failed the most and were seen longest ago.
    auto worst = peers_.end();
    for (auto it = peers_.begin(); it != peers_.end(); ++it) {
        if (it->second.connected) continue;
        if (worst == peers_.end() ||
            std::make_tuple(it->second.failcount, -it->second.last_seen.time_since_epoch().count()) >
                std::make_tuple(worst->second.failcount, -worst->second.last_seen.time_since_epoch().count()))
            worst = it;
    }
    if (worst != peers_.end()) peers_.erase(worst);
}

}  // namespace mn::engine
