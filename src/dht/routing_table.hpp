// Kademlia routing table (BEP 5) for one address family: buckets that split
// around our own id, per-bucket replacement caches, the good / questionable /
// bad node model, BEP 42-aware insertion and per-network IP restrictions.
#pragma once

#include <optional>
#include <vector>

#include "base/endpoint.hpp"
#include "dht/krpc.hpp"
#include "dht/node_id.hpp"

namespace mn::dht {

struct NodeEntry {
    NodeId id{};
    Endpoint ep;
    TimePoint first_seen{};
    TimePoint last_response{};  // last reply to one of our queries ({} = never)
    TimePoint last_query{};     // last query it sent us ({} = never)
    TimePoint last_ping{};      // last maintenance ping we sent ({} = never)
    u32 rtt_ms = 0;             // smoothed round-trip time, 0 = unknown
    u8 fail_count = 0;          // consecutive timeouts
    bool confirmed = false;     // has responded to us at least once
    bool verified = false;      // id matches the IP per BEP 42 (or the IP is exempt)

    // BEP 5: responded within 15 minutes, or ever responded and queried us
    // within 15 minutes; and not currently failing.
    bool good(TimePoint now) const;
    // Failed twice in a row (once if it never responded at all).
    bool bad() const { return fail_count >= (confirmed ? 2 : 1); }
};

struct RoutingConfig {
    size_t bucket_size = 8;       // k
    bool extended = true;         // far buckets hold 16x/8x/4x/2x k nodes (as libtorrent)
    bool restrict_ips = true;     // one node per IP; one per /24 (/64) per bucket
    bool enforce_node_id = false;  // reject ids that fail BEP 42 (otherwise only deprioritise)
};

class RoutingTable {
public:
    static constexpr Duration kGoodTime = std::chrono::minutes(15);
    static constexpr Duration kRefreshInterval = std::chrono::minutes(15);
    static constexpr Duration kSparseRefreshInterval = std::chrono::minutes(5);
    static constexpr Duration kQuestionablePingInterval = std::chrono::seconds(60);
    static constexpr u8 kMaxFailsWithoutReplacement = 5;
    static constexpr size_t kMaxBuckets = 160;

    enum class Contact : u8 { query, response };
    enum class AddResult : u8 { added, updated, replacement, rejected };
    enum class Filter : u8 { alive, confirmed };  // alive = not bad; confirmed = responded & not failing

    RoutingTable(const NodeId& self, RoutingConfig cfg);

    const NodeId& self() const { return self_; }
    const RoutingConfig& config() const { return cfg_; }

    // A node replied to us (response) or sent us a query. `rtt` is only used
    // for responses.
    AddResult heard_from(const NodeId& id, const Endpoint& ep, Contact c, TimePoint now, Duration rtt = {});
    // A query to this node timed out.
    void node_failed(const NodeId& id, const Endpoint& ep, TimePoint now);
    void mark_pinged(const NodeId& id, TimePoint now);

    const NodeEntry* find(const NodeId& id) const;
    std::vector<NodeInfo> closest(const NodeId& target, size_t count, Filter filter) const;

    // The node most in need of a ping: never-pinged unconfirmed nodes first,
    // then questionable ones (not good, not pinged in the last minute).
    std::optional<NodeEntry> next_ping(TimePoint now) const;

    // Bucket whose range has seen no activity for 15 minutes (5 for sparse far buckets).
    std::optional<size_t> bucket_to_refresh(TimePoint now) const;
    NodeId refresh_target(size_t bucket) const;
    void mark_refreshed(size_t bucket, TimePoint now);

    // Every node, live buckets first; with `replacements` also the caches.
    std::vector<NodeEntry> entries(bool replacements) const;
    // Re-inserts a node with its history (used after our id changes).
    void restore(const NodeEntry& e, TimePoint now);

    struct Counts {
        size_t buckets = 0;
        size_t good = 0;
        size_t questionable = 0;  // responded before, not good now
        size_t unconfirmed = 0;   // never responded to us
        size_t replacements = 0;
    };
    Counts counts(TimePoint now) const;
    size_t size() const;  // nodes in live buckets
    size_t num_buckets() const { return buckets_.size(); }
    size_t bucket_limit(size_t bucket) const;
    size_t bucket_index(const NodeId& id) const;
    size_t bucket_live_size(size_t bucket) const { return buckets_[bucket].live.size(); }
    size_t bucket_replacement_size(size_t bucket) const { return buckets_[bucket].repl.size(); }
    // Coarse network size estimate from the depth of the table (libtorrent's).
    u64 size_estimate() const;

private:
    struct Bucket {
        std::vector<NodeEntry> live;
        std::vector<NodeEntry> repl;
        TimePoint last_active{};
    };
    struct Loc {
        size_t bucket;
        bool repl;
        size_t index;
    };

    AddResult insert(NodeEntry e, TimePoint now);
    bool add_replacement(Bucket& b, NodeEntry e, TimePoint now);
    void split(TimePoint now);
    void rebalance(size_t bucket, TimePoint now);
    void promote(size_t bucket, TimePoint now);
    std::optional<Loc> find_endpoint(const Endpoint& ep) const;
    std::optional<Loc> find_ip(const IpAddress& ip) const;
    bool prefix_taken(const Bucket& b, const IpAddress& ip) const;
    NodeEntry& at(const Loc& l) { return l.repl ? buckets_[l.bucket].repl[l.index] : buckets_[l.bucket].live[l.index]; }
    void erase(const Loc& l, TimePoint now);
    static void touch(NodeEntry& e, Contact c, TimePoint now, Duration rtt);

    NodeId self_;
    RoutingConfig cfg_;
    std::vector<Bucket> buckets_;
};

}  // namespace mn::dht
