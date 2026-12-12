#include "dht/lookup.hpp"

#include <algorithm>

namespace mn::dht {

Lookup::Lookup(u64 id_, LookupKind kind_, const NodeId& target_, size_t k_, size_t max_candidates, bool restrict_ips)
    : id(id_), kind(kind_), target(target_), k(k_), max_candidates_(std::max(max_candidates, k_)),
      restrict_ips_(restrict_ips) {}

bool Lookup::add_initial(const Endpoint& ep) {
    if (initial_.size() >= kMaxInitial) return false;
    for (const Candidate& c : initial_)
        if (c.ep == ep) return false;
    for (const Candidate& c : cands_)
        if (c.ep == ep) return false;
    Candidate c;
    c.ep = ep;
    c.id_known = false;
    initial_.push_back(std::move(c));
    return true;
}

bool Lookup::add(const NodeInfo& n) {
    for (const Candidate& c : cands_)
        if (c.ep == n.ep || c.id == n.id) return false;
    for (const Candidate& c : initial_)
        if (c.ep == n.ep) return false;

    const bool limit_prefix = restrict_ips_ && n.ep.addr.is_global();
    const u64 prefix = limit_prefix ? ip_prefix_key(n.ep.addr) : 0;
    if (limit_prefix && prefixes_.count(prefix)) return false;

    auto less = [&](const Candidate& c, const NodeId& id) { return closer(c.id, id, target); };
    auto pos = std::lower_bound(cands_.begin(), cands_.end(), n.id, less);
    if (cands_.size() >= max_candidates_) {
        if (pos == cands_.end()) return false;
        // Drop the farthest candidate we have not contacted yet.
        auto victim = std::find_if(cands_.rbegin(), cands_.rend(),
                                   [](const Candidate& c) { return c.state == CandidateState::fresh; });
        if (victim == cands_.rend() || std::distance(cands_.begin(), victim.base()) - 1 < pos - cands_.begin())
            return false;
        cands_.erase(std::next(victim).base());
        pos = std::lower_bound(cands_.begin(), cands_.end(), n.id, less);
    }
    if (limit_prefix) prefixes_.insert(prefix);

    Candidate c;
    c.id = n.id;
    c.ep = n.ep;
    cands_.insert(pos, std::move(c));
    return true;
}

Candidate* Lookup::find(const Endpoint& ep) {
    for (Candidate& c : initial_)
        if (c.ep == ep) return &c;
    for (Candidate& c : cands_)
        if (c.ep == ep) return &c;
    return nullptr;
}

void Lookup::update_id(const Endpoint& ep, const NodeId& id_) {
    for (Candidate& c : initial_) {
        if (c.ep == ep) {
            c.id = id_;
            c.id_known = true;
            return;
        }
    }
    auto it = std::find_if(cands_.begin(), cands_.end(), [&](const Candidate& c) { return c.ep == ep; });
    if (it == cands_.end() || it->id == id_) return;
    // Two candidates must never share an id: a node answering with the id of
    // another candidate is lying about one of them; keep it where it was.
    for (const Candidate& c : cands_)
        if (c.id == id_) return;
    Candidate moved = std::move(*it);
    cands_.erase(it);
    moved.id = id_;
    auto pos = std::lower_bound(cands_.begin(), cands_.end(), id_,
                                [&](const Candidate& c, const NodeId& x) { return closer(c.id, x, target); });
    cands_.insert(pos, std::move(moved));
}

std::vector<Endpoint> Lookup::add_peers(const std::vector<Endpoint>& peers) {
    std::vector<Endpoint> fresh;
    for (const Endpoint& p : peers) {
        if (peers_.size() >= kMaxPeers) break;
        if (peers_.insert(p).second) fresh.push_back(p);
    }
    return fresh;
}

}  // namespace mn::dht
