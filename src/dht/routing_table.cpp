#include "dht/routing_table.hpp"

#include <algorithm>

namespace mn::dht {

namespace {

bool recent(TimePoint t, TimePoint now, Duration d) { return t != TimePoint{} && now - t < d; }
bool older_than(TimePoint t, TimePoint now, Duration d) { return t == TimePoint{} || now - t >= d; }

TimePoint last_seen(const NodeEntry& e) { return std::max(e.last_response, e.last_query); }

// Higher is better: used to decide which node to keep when space is short.
int rank(const NodeEntry& e, TimePoint now) {
    if (e.bad()) return 0;
    if (!e.confirmed) return 1;
    if (!e.good(now)) return 2;
    return 3;
}

bool worse(const NodeEntry& a, const NodeEntry& b, TimePoint now) {
    const int ra = rank(a, now), rb = rank(b, now);
    if (ra != rb) return ra < rb;
    return last_seen(a) < last_seen(b);
}

std::vector<NodeEntry>::iterator find_id(std::vector<NodeEntry>& v, const NodeId& id) {
    return std::find_if(v.begin(), v.end(), [&](const NodeEntry& e) { return e.id == id; });
}

std::vector<NodeEntry>::iterator best_replacement(std::vector<NodeEntry>& repl, TimePoint now) {
    return std::max_element(repl.begin(), repl.end(),
                            [&](const NodeEntry& a, const NodeEntry& b) { return worse(a, b, now); });
}

}  // namespace

bool NodeEntry::good(TimePoint now) const {
    if (!confirmed || fail_count > 0) return false;
    return recent(last_response, now, RoutingTable::kGoodTime) || recent(last_query, now, RoutingTable::kGoodTime);
}

RoutingTable::RoutingTable(const NodeId& self, RoutingConfig cfg) : self_(self), cfg_(cfg) {
    if (cfg_.bucket_size == 0) cfg_.bucket_size = 8;
    buckets_.emplace_back();
}

size_t RoutingTable::bucket_limit(size_t bucket) const {
    static constexpr size_t kMultiplier[] = {16, 8, 4, 2};
    if (cfg_.extended && bucket < std::size(kMultiplier)) return cfg_.bucket_size * kMultiplier[bucket];
    return cfg_.bucket_size;
}

size_t RoutingTable::bucket_index(const NodeId& id) const {
    const size_t cpl = static_cast<size_t>(common_prefix_bits(self_, id));
    return std::min(cpl, buckets_.size() - 1);
}

void RoutingTable::touch(NodeEntry& e, Contact c, TimePoint now, Duration rtt) {
    if (c == Contact::response) {
        e.last_response = now;
        e.confirmed = true;
        e.fail_count = 0;
        const i64 ms = to_ms(rtt);
        if (ms > 0) {
            const u32 sample = static_cast<u32>(std::min<i64>(ms, 60000));
            e.rtt_ms = e.rtt_ms == 0 ? sample : (e.rtt_ms * 3 + sample) / 4;
        }
    } else {
        e.last_query = now;
    }
}

RoutingTable::AddResult RoutingTable::heard_from(const NodeId& id, const Endpoint& ep, Contact c, TimePoint now,
                                                 Duration rtt) {
    if (id == self_) return AddResult::rejected;
    const bool response = c == Contact::response;
    const bool verified = bep42_verify(id, ep.addr);
    if (cfg_.enforce_node_id && !verified) return AddResult::rejected;

    // Already known under this id?
    const size_t bi = bucket_index(id);
    for (bool in_repl : {false, true}) {
        std::vector<NodeEntry>& list = in_repl ? buckets_[bi].repl : buckets_[bi].live;
        auto it = find_id(list, id);
        if (it == list.end()) continue;
        if (it->ep != ep) {
            // Same id from a new address. Only believe it on an authenticated
            // response, and only if the old address is not known to work.
            if (!response || it->good(now)) return AddResult::rejected;
            auto other = find_endpoint(ep);
            if (other) return AddResult::rejected;
            if (cfg_.restrict_ips && ep.addr.is_global() && it->ep.addr != ep.addr && find_ip(ep.addr))
                return AddResult::rejected;
            it->ep = ep;
            it->verified = verified;
            it->fail_count = 0;
        }
        touch(*it, c, now, rtt);
        if (in_repl && response) promote(bi, now);
        return AddResult::updated;
    }

    // Another id at the same address?
    if (auto loc = find_endpoint(ep)) {
        // Either the node restarted with a new id or someone is spoofing. Keep
        // a working entry unless the new id is backed by a real response.
        if (at(*loc).good(now) && !response) return AddResult::rejected;
        erase(*loc, now);
    } else if (cfg_.restrict_ips && ep.addr.is_global()) {
        if (auto same_ip = find_ip(ep.addr)) {
            if (!response || at(*same_ip).good(now)) return AddResult::rejected;
            erase(*same_ip, now);
        }
    }

    NodeEntry e;
    e.id = id;
    e.ep = ep;
    e.first_seen = now;
    e.verified = verified;
    touch(e, c, now, rtt);
    return insert(std::move(e), now);
}

RoutingTable::AddResult RoutingTable::insert(NodeEntry e, TimePoint now) {
    for (size_t guard = 0; guard <= kMaxBuckets; ++guard) {
        const size_t bi = bucket_index(e.id);
        Bucket& b = buckets_[bi];
        if (cfg_.restrict_ips && e.ep.addr.is_global() && prefix_taken(b, e.ep.addr)) return AddResult::rejected;
        if (b.live.size() < bucket_limit(bi)) {
            b.live.push_back(std::move(e));
            b.last_active = now;
            return AddResult::added;
        }
        // BEP 5: a bad node is replaced by the new one.
        auto bad = std::find_if(b.live.begin(), b.live.end(), [](const NodeEntry& n) { return n.bad(); });
        if (bad != b.live.end()) {
            *bad = std::move(e);
            b.last_active = now;
            return AddResult::added;
        }
        // BEP 42 leniency (as libtorrent): unverified ids are accepted, but a
        // responsive node with a verified id displaces an unverified one.
        if (e.confirmed && e.verified && !bep42_exempt(e.ep.addr)) {
            auto unverified = std::find_if(b.live.begin(), b.live.end(), [](const NodeEntry& n) { return !n.verified; });
            if (unverified != b.live.end()) {
                NodeEntry old = std::move(*unverified);
                *unverified = std::move(e);
                b.last_active = now;
                add_replacement(b, std::move(old), now);
                return AddResult::added;
            }
        }
        // Only the bucket containing our own id splits, and only for nodes that
        // answered us: spoofed queries must not be able to deepen the table.
        if (e.confirmed && bi + 1 == buckets_.size() && buckets_.size() < kMaxBuckets) {
            split(now);
            continue;
        }
        return add_replacement(b, std::move(e), now) ? AddResult::replacement : AddResult::rejected;
    }
    return AddResult::rejected;
}

bool RoutingTable::add_replacement(Bucket& b, NodeEntry e, TimePoint now) {
    if (e.bad()) return false;
    const size_t limit = cfg_.bucket_size;
    if (b.repl.size() < limit) {
        b.repl.push_back(std::move(e));
        return true;
    }
    auto victim = std::min_element(b.repl.begin(), b.repl.end(),
                                   [&](const NodeEntry& x, const NodeEntry& y) { return worse(x, y, now); });
    if (!worse(*victim, e, now)) return false;  // everything cached is at least as useful
    *victim = std::move(e);
    return true;
}

void RoutingTable::split(TimePoint now) {
    const size_t n = buckets_.size();  // index of the new bucket
    Bucket nb;
    {
        Bucket& old = buckets_[n - 1];
        auto move_deeper = [&](std::vector<NodeEntry>& from, std::vector<NodeEntry>& to) {
            auto it = std::stable_partition(from.begin(), from.end(), [&](const NodeEntry& x) {
                return static_cast<size_t>(common_prefix_bits(self_, x.id)) < n;
            });
            to.assign(std::make_move_iterator(it), std::make_move_iterator(from.end()));
            from.erase(it, from.end());
        };
        move_deeper(old.live, nb.live);
        move_deeper(old.repl, nb.repl);
        nb.last_active = now;
    }
    buckets_.push_back(std::move(nb));
    rebalance(n - 1, now);
    rebalance(n, now);
}

void RoutingTable::rebalance(size_t bi, TimePoint now) {
    Bucket& b = buckets_[bi];
    const size_t limit = bucket_limit(bi);
    while (b.live.size() > limit) {
        auto w = std::min_element(b.live.begin(), b.live.end(),
                                  [&](const NodeEntry& x, const NodeEntry& y) { return worse(x, y, now); });
        NodeEntry e = std::move(*w);
        b.live.erase(w);
        add_replacement(b, std::move(e), now);
    }
    while (b.repl.size() > cfg_.bucket_size) {
        auto w = std::min_element(b.repl.begin(), b.repl.end(),
                                  [&](const NodeEntry& x, const NodeEntry& y) { return worse(x, y, now); });
        b.repl.erase(w);
    }
    promote(bi, now);
}

void RoutingTable::promote(size_t bi, TimePoint now) {
    Bucket& b = buckets_[bi];
    const size_t limit = bucket_limit(bi);
    // The best cached node takes the slot of a bad live node...
    for (NodeEntry& live : b.live) {
        if (b.repl.empty()) break;
        if (!live.bad()) continue;
        auto r = best_replacement(b.repl, now);
        live = std::move(*r);
        b.repl.erase(r);
    }
    // ...and fills free slots.
    while (b.live.size() < limit && !b.repl.empty()) {
        auto r = best_replacement(b.repl, now);
        b.live.push_back(std::move(*r));
        b.repl.erase(r);
    }
}

void RoutingTable::node_failed(const NodeId& id, const Endpoint& ep, TimePoint now) {
    const size_t bi = bucket_index(id);
    Bucket& b = buckets_[bi];
    auto it = find_id(b.live, id);
    if (it != b.live.end()) {
        if (it->ep != ep) return;
        if (it->fail_count < 255) ++it->fail_count;
        if (!it->bad()) return;
        if (!b.repl.empty()) {
            auto r = best_replacement(b.repl, now);
            *it = std::move(*r);
            b.repl.erase(r);
        } else if (!it->confirmed || it->fail_count >= kMaxFailsWithoutReplacement) {
            b.live.erase(it);
        }
        return;
    }
    it = find_id(b.repl, id);
    if (it != b.repl.end() && it->ep == ep) {
        if (it->fail_count < 255) ++it->fail_count;
        if (it->bad()) b.repl.erase(it);
    }
}

void RoutingTable::mark_pinged(const NodeId& id, TimePoint now) {
    Bucket& b = buckets_[bucket_index(id)];
    for (auto* list : {&b.live, &b.repl}) {
        auto it = find_id(*list, id);
        if (it != list->end()) {
            it->last_ping = now;
            return;
        }
    }
}

const NodeEntry* RoutingTable::find(const NodeId& id) const {
    const Bucket& b = buckets_[bucket_index(id)];
    for (const auto* list : {&b.live, &b.repl})
        for (const NodeEntry& e : *list)
            if (e.id == id) return &e;
    return nullptr;
}

std::vector<NodeInfo> RoutingTable::closest(const NodeId& target, size_t count, Filter filter) const {
    std::vector<const NodeEntry*> pool;
    for (const Bucket& b : buckets_) {
        for (const NodeEntry& e : b.live) {
            if (e.bad()) continue;
            if (filter == Filter::confirmed && (!e.confirmed || e.fail_count > 0)) continue;
            pool.push_back(&e);
        }
    }
    const size_t n = std::min(count, pool.size());
    std::partial_sort(pool.begin(), pool.begin() + static_cast<std::ptrdiff_t>(n), pool.end(),
                      [&](const NodeEntry* a, const NodeEntry* b) { return closer(a->id, b->id, target); });
    std::vector<NodeInfo> out;
    out.reserve(n);
    for (size_t i = 0; i < n; ++i) out.push_back(NodeInfo{pool[i]->id, pool[i]->ep});
    return out;
}

std::optional<NodeEntry> RoutingTable::next_ping(TimePoint now) const {
    const NodeEntry* best = nullptr;
    int best_priority = 0;
    for (const Bucket& b : buckets_) {
        for (const NodeEntry& e : b.live) {
            int priority;
            if (!e.confirmed) {
                if (e.last_ping != TimePoint{}) continue;  // one chance: a timeout removes it
                priority = 2;
            } else if (!e.good(now)) {
                if (!older_than(e.last_ping, now, kQuestionablePingInterval)) continue;
                priority = 1;
            } else {
                continue;
            }
            if (!best || priority > best_priority ||
                (priority == best_priority && last_seen(e) < last_seen(*best))) {
                best = &e;
                best_priority = priority;
            }
        }
    }
    if (!best) return std::nullopt;
    return *best;
}

std::optional<size_t> RoutingTable::bucket_to_refresh(TimePoint now) const {
    std::optional<size_t> best;
    for (size_t i = 0; i < buckets_.size(); ++i) {
        const Bucket& b = buckets_[i];
        const bool sparse = i + 1 < buckets_.size() && b.live.size() < bucket_limit(i) / 2;
        if (!older_than(b.last_active, now, sparse ? kSparseRefreshInterval : kRefreshInterval)) continue;
        if (!best || b.last_active < buckets_[*best].last_active) best = i;
    }
    return best;
}

NodeId RoutingTable::refresh_target(size_t bucket) const {
    const bool last = bucket + 1 >= buckets_.size();
    return random_id_with_prefix(self_, static_cast<int>(bucket), !last);
}

void RoutingTable::mark_refreshed(size_t bucket, TimePoint now) {
    if (bucket < buckets_.size()) buckets_[bucket].last_active = now;
}

std::vector<NodeEntry> RoutingTable::entries(bool replacements) const {
    std::vector<NodeEntry> out;
    for (const Bucket& b : buckets_) out.insert(out.end(), b.live.begin(), b.live.end());
    if (replacements)
        for (const Bucket& b : buckets_) out.insert(out.end(), b.repl.begin(), b.repl.end());
    return out;
}

void RoutingTable::restore(const NodeEntry& e, TimePoint now) {
    if (e.id == self_ || find(e.id) || find_endpoint(e.ep)) return;
    if (cfg_.enforce_node_id && !e.verified) return;
    if (cfg_.restrict_ips && e.ep.addr.is_global() && find_ip(e.ep.addr)) return;
    insert(e, now);
}

RoutingTable::Counts RoutingTable::counts(TimePoint now) const {
    Counts c;
    c.buckets = buckets_.size();
    for (const Bucket& b : buckets_) {
        for (const NodeEntry& e : b.live) {
            if (!e.confirmed) ++c.unconfirmed;
            else if (e.good(now)) ++c.good;
            else ++c.questionable;
        }
        c.replacements += b.repl.size();
    }
    return c;
}

size_t RoutingTable::size() const {
    size_t n = 0;
    for (const Bucket& b : buckets_) n += b.live.size();
    return n;
}

u64 RoutingTable::size_estimate() const {
    // Each bucket i covers 1/2^(i+1) of the id space; the deepest full bucket
    // tells how dense the network is around us.
    const size_t k = cfg_.bucket_size;
    size_t deepest = 0, deepest_size = 0;
    for (size_t i = 0; i < buckets_.size(); ++i) {
        deepest_size = buckets_[i].live.size();
        if (deepest_size < k) break;
        ++deepest;
    }
    if (deepest == 0) return deepest_size;
    if (deepest > 62) deepest = 62;
    if (deepest_size < k / 2) return (u64{1} << deepest) * k;
    return (u64{2} << deepest) * deepest_size;
}

std::optional<RoutingTable::Loc> RoutingTable::find_endpoint(const Endpoint& ep) const {
    for (size_t i = 0; i < buckets_.size(); ++i) {
        const Bucket& b = buckets_[i];
        for (size_t j = 0; j < b.live.size(); ++j)
            if (b.live[j].ep == ep) return Loc{i, false, j};
        for (size_t j = 0; j < b.repl.size(); ++j)
            if (b.repl[j].ep == ep) return Loc{i, true, j};
    }
    return std::nullopt;
}

std::optional<RoutingTable::Loc> RoutingTable::find_ip(const IpAddress& ip) const {
    for (size_t i = 0; i < buckets_.size(); ++i) {
        const Bucket& b = buckets_[i];
        for (size_t j = 0; j < b.live.size(); ++j)
            if (b.live[j].ep.addr == ip) return Loc{i, false, j};
        for (size_t j = 0; j < b.repl.size(); ++j)
            if (b.repl[j].ep.addr == ip) return Loc{i, true, j};
    }
    return std::nullopt;
}

bool RoutingTable::prefix_taken(const Bucket& b, const IpAddress& ip) const {
    const u64 key = ip_prefix_key(ip);
    for (const auto* list : {&b.live, &b.repl})
        for (const NodeEntry& e : *list)
            if (ip_prefix_key(e.ep.addr) == key) return true;
    return false;
}

void RoutingTable::erase(const Loc& l, TimePoint now) {
    auto& list = l.repl ? buckets_[l.bucket].repl : buckets_[l.bucket].live;
    list.erase(list.begin() + static_cast<std::ptrdiff_t>(l.index));
    if (!l.repl) promote(l.bucket, now);
}

}  // namespace mn::dht
