// State of one iterative Kademlia lookup: the candidate set ordered by XOR
// distance to the target. The Node decides what to send; this class only
// keeps the bookkeeping (dedup, network-diversity limits, caps).
#pragma once

#include <functional>
#include <string>
#include <unordered_set>
#include <vector>

#include "dht/bloom.hpp"
#include "dht/dht.hpp"
#include "dht/krpc.hpp"

namespace mn::dht {

enum class LookupKind : u8 { get_peers, find_node, bootstrap, refresh };

enum class CandidateState : u8 { fresh, in_flight, responded, failed };

struct Candidate {
    NodeId id{};
    Endpoint ep;
    std::string token;  // get_peers write token, for the announce
    CandidateState state = CandidateState::fresh;
    bool slow = false;      // in flight past the short timeout: no longer holds a slot
    bool id_known = true;   // false for bootstrap routers until they answer
};

class Lookup {
public:
    Lookup(u64 id, LookupKind kind, const NodeId& target, size_t k, size_t max_candidates, bool restrict_ips);

    // Endpoint without a known id (bootstrap router). Queried first, never
    // counted among the k closest. Capped at 32.
    bool add_initial(const Endpoint& ep);
    // Node learned from the routing table or a response. Rejected if its id or
    // endpoint is already present, if its /24 (/64) already has a candidate
    // (libtorrent's restrict_search_ips), or if it is farther than every
    // candidate while the set is full.
    bool add(const NodeInfo& n);
    Candidate* find(const Endpoint& ep);
    // The node answered with a different id than we were told: move it.
    void update_id(const Endpoint& ep, const NodeId& id);

    const std::vector<Candidate>& sorted() const { return cands_; }
    std::vector<Candidate>& sorted() { return cands_; }
    std::vector<Candidate>& initial() { return initial_; }
    bool empty() const { return cands_.empty() && initial_.empty(); }

    // Peers seen so far; returns the ones not seen before (capped).
    std::vector<Endpoint> add_peers(const std::vector<Endpoint>& peers);
    size_t peer_count() const { return peers_.size(); }

    u64 id;
    LookupKind kind;
    NodeId target;
    size_t k;
    bool internal = false;  // bootstrap/refresh: no user callbacks
    bool started = false;
    bool finished = false;
    TimePoint created{};
    TimePoint started_at{};
    AnnounceOptions announce;
    std::function<void(const std::vector<Endpoint>&)> on_peers;
    std::function<void(const LookupResult&)> on_done;

    size_t queries_sent = 0;
    size_t responses = 0;
    size_t scrape_responses = 0;
    ScrapeBloom bf_seeds;
    ScrapeBloom bf_peers;

    static constexpr size_t kMaxPeers = 8192;
    static constexpr size_t kMaxInitial = 32;

private:
    std::vector<Candidate> initial_;
    std::vector<Candidate> cands_;
    std::unordered_set<u64> prefixes_;
    std::unordered_set<Endpoint> peers_;
    size_t max_candidates_;
    bool restrict_ips_;
};

}  // namespace mn::dht
