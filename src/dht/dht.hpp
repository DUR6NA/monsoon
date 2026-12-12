// Mainline DHT node (BEP 5, 32, 33, 42, 43), sans-IO.
//
// The engine runs one Node per address family over its UDP sockets:
//
//   dht::Node node(cfg, [&](const Endpoint& to, ByteSpan b) { udp.send_to(to, b); });
//   node.bootstrap(resolved_router_endpoints, now);
//   ... for every datagram starting with 'd':  node.on_packet(from, bytes, now);
//   ... every 100 ms - 1 s:                     node.tick(now);
//   node.get_peers(info_hash, now, on_peers, on_done, {.announce = true, .port = 6881});
//
// Threading and callbacks: a Node is single-threaded (the network thread) and
// never reads the clock or touches sockets. SendFn is called synchronously
// from on_packet/tick/bootstrap/add_node/get_peers and must not call back into
// the Node. User callbacks (on_peers, on_done, the external-IP callback) run
// only from on_packet() or tick(), never from the call that registered them,
// never after cancel(), and never after the Node is destroyed. Callbacks may
// call any Node method, including cancel(), get_peers() and destroying the
// Node.
#pragma once

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "base/endpoint.hpp"
#include "base/error.hpp"
#include "base/hash.hpp"
#include "base/types.hpp"

namespace mn::dht {

using NodeId = Hash20;

struct Config {
    IpAddress::Family family = IpAddress::Family::v4;
    bool read_only = false;               // BEP 43: never answer queries, ask others not to store us
    size_t bucket_size = 8;               // k
    bool extended_routing_table = true;   // far buckets hold 16x/8x/4x/2x k nodes (fewer hops)
    size_t lookup_alpha = 3;              // queries in flight per lookup
    size_t max_active_lookups = 32;       // concurrent get_peers lookups; more are queued
    int max_queries_per_second = 80;      // our outgoing query budget (burst: one second's worth)
    int max_responses_per_second = 300;   // incoming queries answered, all sources together
    int max_queries_per_source = 10;      // per source IP per second before it is blocked
    Duration source_block_time = std::chrono::minutes(5);
    size_t max_stored_torrents = 2000;    // announce_peer storage
    size_t max_peers_per_torrent = 500;
    size_t max_stored_peers = 50000;
    Duration peer_ttl = std::chrono::minutes(30);
    Duration query_timeout = std::chrono::seconds(10);     // a query counts as failed after this
    Duration slow_query_timeout = std::chrono::seconds(2);  // a lookup stops waiting for it after this
    Duration max_lookup_time = std::chrono::seconds(60);
    bool enforce_node_id = false;   // BEP 42 strict: drop nodes whose id doesn't match their IP
    bool restrict_routing_ips = true;  // one node per IP, one per /24 (/64) per bucket
    bool restrict_search_ips = true;   // one node per /24 (/64) in a lookup
    bool learn_external_ip = true;     // adopt the address most nodes report back ("ip", BEP 42)
    std::string client_version = std::string("MN\x00\x01", 4);  // "v" key
};

struct AnnounceOptions {
    bool announce = false;      // announce_peer to the k closest nodes after the lookup
    u16 port = 0;               // our listen port (required unless implied_port)
    bool implied_port = false;  // receivers use our UDP source port instead (uTP / NAT)
    bool seed = false;          // BEP 33: announce as a seed and ask for no seeds back
    bool scrape = true;         // BEP 33: ask for seed/downloader bloom filters
};

struct LookupResult {
    u64 id = 0;
    Hash20 info_hash{};
    size_t nodes_queried = 0;  // queries sent
    size_t responses = 0;
    size_t failures = 0;       // queries without a useful answer by the end (timeouts, errors, pending)
    size_t peers_found = 0;    // distinct peers delivered through on_peers
    size_t announced_to = 0;   // announce_peer queries sent
    // BEP 33 estimates, valid when scrape_responses > 0.
    size_t scrape_responses = 0;
    u64 scrape_seeds = 0;
    u64 scrape_peers = 0;
    bool timed_out = false;    // stopped at Config::max_lookup_time
    bool no_nodes = false;     // nothing to ask: empty routing table and no bootstrap nodes
    Duration elapsed{};
};

struct MethodCounts {
    u64 ping = 0;
    u64 find_node = 0;
    u64 get_peers = 0;
    u64 announce_peer = 0;
    u64 other = 0;
    u64 total() const { return ping + find_node + get_peers + announce_peer + other; }
};

struct Stats {
    NodeId node_id{};
    IpAddress::Family family = IpAddress::Family::v4;
    bool read_only = false;
    std::optional<IpAddress> external_ip;  // set by the engine or learned from nodes
    bool node_id_verified = false;         // our id matches external_ip per BEP 42

    // Routing table
    size_t buckets = 0;
    size_t nodes_good = 0;
    size_t nodes_questionable = 0;
    size_t nodes_unconfirmed = 0;
    size_t replacement_nodes = 0;
    u64 estimated_dht_size = 0;   // nodes in the whole DHT

    // Activity
    size_t active_lookups = 0;
    size_t queued_lookups = 0;
    size_t outstanding_queries = 0;
    MethodCounts queries_out;
    MethodCounts queries_in;
    u64 responses_in = 0;
    u64 responses_out = 0;
    u64 errors_in = 0;            // KRPC error replies received
    u64 errors_out = 0;           // KRPC errors we sent
    u64 timeouts = 0;             // our queries that got no answer
    u64 announces_stored = 0;     // announce_peer accepted from others
    u64 bytes_in = 0, bytes_out = 0;
    u64 packets_in = 0, packets_out = 0;
    u64 dropped_malformed = 0;    // 'd'-prefixed datagrams that are not KRPC
    u64 dropped_rate_limited = 0; // incoming queries dropped by per-source / global limits
    u64 dropped_unexpected = 0;   // replies matching no outstanding query, or invalid ones
    u64 queries_deferred = 0;     // our queries held back by the outgoing budget

    // Reachability: any incoming query means our UDP port receives traffic;
    // "unsolicited" ones come from IPs we have not sent anything to in the
    // last 10+ minutes, which a NAT/firewall without a port forward would
    // block. No unsolicited queries after a few minutes => not reachable.
    u64 incoming_queries_seen = 0;
    std::optional<TimePoint> last_incoming_query;
    u64 unsolicited_queries_seen = 0;
    std::optional<TimePoint> last_unsolicited_query;

    // Storage (peers announced to us)
    size_t stored_torrents = 0;
    size_t stored_peers = 0;

    bool bootstrapped = false;    // at least one good node
};

class Node {
public:
    using SendFn = std::function<void(const Endpoint&, ByteSpan)>;
    using PeersFn = std::function<void(const std::vector<Endpoint>&)>;
    using DoneFn = std::function<void(const LookupResult&)>;

    // A zero `initial_id` means random (it is replaced by a BEP 42 id once our
    // external IP is known).
    Node(Config cfg, SendFn send, Hash20 initial_id = {});
    ~Node();
    Node(const Node&) = delete;
    Node& operator=(const Node&) = delete;

    // Feeds one datagram. Returns true if it was a KRPC message (even one we
    // chose to drop); false means it is not ours (wrong family, not bencoded).
    bool on_packet(const Endpoint& from, ByteSpan data, TimePoint now);
    // Timeouts, retries, bucket refresh, token rotation, storage expiry. Call
    // every 100 ms - 1 s; timeout precision is the tick interval.
    void tick(TimePoint now);

    // Router endpoints (resolved by the engine). They are queried to find
    // real nodes but never stored in the routing table. Re-bootstraps from
    // them automatically (with backoff) while the routing table is empty.
    void bootstrap(std::vector<Endpoint> nodes, TimePoint now);
    // A possible node (PORT message, PEX, ...): pinged, added if it answers.
    void add_node(const Endpoint& ep, TimePoint now);

    // Iterative get_peers lookup. `on_peers` gets new peers as they arrive
    // (possibly several times), `on_done` once at the end. With
    // announce.announce, announce_peer is sent to the k closest nodes that
    // returned a token. Returns the lookup id (never 0).
    u64 get_peers(const Hash20& info_hash, TimePoint now, PeersFn on_peers, DoneFn on_done,
                  AnnounceOptions announce = {});
    // Stops a lookup; none of its callbacks run afterwards. Unknown ids are ignored.
    void cancel(u64 lookup_id);

    // Our external address (from the engine: trackers, port mapping, ...).
    // Regenerates the node id when it does not satisfy BEP 42 for this IP.
    void set_external_ip(const IpAddress& ip, TimePoint now);
    // Called (from on_packet) when nodes' reports change our external IP.
    void set_external_ip_callback(std::function<void(const IpAddress&)> cb);
    // Lets this node answer BEP 32 "want" requests for the other family from
    // `other`'s routing table. Clear (nullptr) before destroying `other`.
    void set_other_family(const Node* other);

    const NodeId& id() const;
    Stats stats() const;
    // Up to `count` confirmed nodes closest to `target`.
    std::vector<std::pair<NodeId, Endpoint>> closest_nodes(const Hash20& target, size_t count) const;

    // Bencoded {id, nodes|nodes6 (good nodes, compact)}.
    Bytes save_state() const;
    // Restores the id (unless it conflicts with a known external IP) and
    // remembers the nodes as bootstrap candidates.
    Error load_state(ByteSpan data, TimePoint now);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace mn::dht
