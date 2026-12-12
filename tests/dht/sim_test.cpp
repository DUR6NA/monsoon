// A simulated network of ~200 nodes on a virtual clock with latency and
// packet loss: bootstrap, BEP 42 id adoption through IP votes, announce and
// get_peers end to end (IPv4 and IPv6), BEP 33 scrape and BEP 43 read-only.
#include <algorithm>
#include <cstdio>

#include "base/test.hpp"
#include "dht/node_id.hpp"
#include "dht_test_util.hpp"

using namespace mn;
using namespace mn::dht;
using namespace mn::dht::testing;

namespace {

constexpr size_t kNodes = 200;

Endpoint addr_v4(size_t i) { return Endpoint(IpAddress::v4(20, static_cast<u8>(i >> 8), static_cast<u8>(i), 1), 6881); }
Endpoint addr_v6(size_t i) {
    std::array<u8, 16> b{0x20, 0x01, 0x0d, 0xb8, 0, 0, static_cast<u8>(i >> 8), static_cast<u8>(i)};
    b[15] = 1;
    return Endpoint(IpAddress::v6(b), 6881);
}

struct Lookup {
    std::vector<Endpoint> peers;
    LookupResult result;
    bool done = false;
};

void start_lookup(SimNet& net, size_t who, const Hash20& ih, Lookup& out, AnnounceOptions ao = {}) {
    net.nodes[who]->get_peers(
        ih, net.now, [&out](const std::vector<Endpoint>& p) { out.peers.insert(out.peers.end(), p.begin(), p.end()); },
        [&out](const LookupResult& r) {
            out.result = r;
            out.done = true;
        },
        ao);
}

bool contains(const std::vector<Endpoint>& v, const Endpoint& e) { return std::find(v.begin(), v.end(), e) != v.end(); }

void run_scenario(bool v6) {
    SimNet net;
    net.loss = 0.02;
    Config cfg;
    cfg.family = v6 ? IpAddress::Family::v6 : IpAddress::Family::v4;
    cfg.extended_routing_table = !v6;  // IPv6 run: plain k-buckets, more hops per lookup
    for (size_t i = 0; i < kNodes; ++i) net.add(v6 ? addr_v6(i) : addr_v4(i), cfg);
    // A read-only (BEP 43) client.
    Config ro = cfg;
    ro.read_only = true;
    const size_t ro_index = net.add(v6 ? addr_v6(kNodes) : addr_v4(kNodes), ro);

    // Half the nodes know their external address (BEP 42 ids from the start);
    // the others learn it from the "ip" field of responses.
    for (size_t i = 0; i < kNodes; i += 2) net.nodes[i]->set_external_ip(net.eps[i].addr, net.now);
    for (size_t i = 1; i < net.nodes.size(); ++i) {
        net.nodes[i]->bootstrap({net.eps[0]}, net.now);
        net.run_for(std::chrono::milliseconds(100));
    }
    net.run_for(std::chrono::minutes(3));

    size_t healthy = 0, verified = 0;
    for (size_t i = 0; i < kNodes; ++i) {
        const Stats s = net.nodes[i]->stats();
        if (s.nodes_good >= 8) ++healthy;
        if (s.node_id_verified) ++verified;
    }
    std::fprintf(stderr, "    %s: %zu/%zu nodes with >= 8 good nodes, %zu BEP 42 ids, %llu datagrams\n",
                 v6 ? "IPv6" : "IPv4", healthy, kNodes, verified, static_cast<unsigned long long>(net.delivered));
    CHECK(healthy >= kNodes * 95 / 100);
    CHECK(verified >= kNodes * 9 / 10);

    // Churn: 10% of the nodes disappear. After 20 minutes of maintenance (pings
    // of questionable nodes, bucket refreshes) nobody hands them out any more.
    std::vector<size_t> dead;
    for (size_t i = 5; dead.size() < kNodes / 10; i += 7)
        if (i != 37 && i != 151 && i != 90) dead.push_back(i);
    for (size_t i : dead) net.nodes[i].reset();
    net.run_for(std::chrono::minutes(20));
    size_t stale_refs = 0, live_healthy = 0;
    u64 timeouts = 0;
    for (size_t i = 0; i < kNodes; ++i) {
        if (!net.nodes[i]) continue;
        const Stats s = net.nodes[i]->stats();
        timeouts += s.timeouts;
        if (s.nodes_good >= 8) ++live_healthy;
        for (const auto& [id, e] : net.nodes[i]->closest_nodes(random_node_id(), 32))
            for (size_t d : dead)
                if (e == net.eps[d]) ++stale_refs;
    }
    std::fprintf(stderr, "    after churn: %zu healthy, %zu stale references, %llu timeouts\n", live_healthy, stale_refs,
                 static_cast<unsigned long long>(timeouts));
    CHECK(live_healthy >= (kNodes - dead.size()) * 95 / 100);
    CHECK_EQ(stale_refs, size_t{0});
    CHECK(timeouts > 0);

    // A downloads and C seeds the same torrent; both announce.
    const Hash20 ih = random_node_id();
    const size_t a = 37, b = 151, c = 90;
    Lookup la, lc, lb, lro;
    AnnounceOptions ao;
    ao.announce = true;
    if (v6) {
        ao.implied_port = true;  // announce our DHT (UDP) port
    } else {
        ao.port = 7000;
    }
    start_lookup(net, a, ih, la, ao);
    AnnounceOptions seed = ao;
    seed.seed = true;
    seed.port = 7001;
    start_lookup(net, c, ih, lc, seed);
    CHECK(net.run_until([&] { return la.done && lc.done; }, std::chrono::seconds(60)));
    CHECK(la.result.announced_to >= size_t{6});
    CHECK(lc.result.announced_to >= size_t{6});
    net.run_for(std::chrono::seconds(5));

    start_lookup(net, b, ih, lb);
    start_lookup(net, ro_index, ih, lro);
    CHECK(net.run_until([&] { return lb.done && lro.done; }, std::chrono::seconds(60)));
    const Endpoint want_a(net.eps[a].addr, v6 ? net.eps[a].port : u16{7000});
    const Endpoint want_c(net.eps[c].addr, v6 ? net.eps[c].port : u16{7001});
    CHECK(contains(lb.peers, want_a));
    CHECK(contains(lb.peers, want_c));
    CHECK(contains(lro.peers, want_a));
    CHECK_EQ(lb.result.peers_found, size_t{2});
    CHECK(lb.result.scrape_responses >= size_t{1});
    CHECK_EQ(lb.result.scrape_seeds, u64{1});
    CHECK_EQ(lb.result.scrape_peers, u64{1});
    CHECK(!lb.result.timed_out);
    std::fprintf(stderr, "    lookup: %zu queries, %zu responses, %zu failures, %.2f s; est. DHT size %llu\n",
                 lb.result.nodes_queried, lb.result.responses, lb.result.failures,
                 std::chrono::duration<double>(lb.result.elapsed).count(),
                 static_cast<unsigned long long>(net.nodes[b]->stats().estimated_dht_size));
    const u64 est = net.nodes[b]->stats().estimated_dht_size;
    CHECK(est >= 50 && est <= 1000);

    // BEP 43: nobody keeps the read-only node, so nobody queries it.
    const Stats ros = net.nodes[ro_index]->stats();
    CHECK_EQ(ros.responses_out, u64{0});
    CHECK_EQ(ros.incoming_queries_seen, u64{0});
    CHECK(ros.nodes_good >= size_t{8});
    for (size_t i = 0; i < kNodes; ++i)
        if (net.nodes[i])
            for (const auto& [id, e] : net.nodes[i]->closest_nodes(ros.node_id, 16)) CHECK(e != net.eps[ro_index]);

    // Reachability: in an open network nodes also get queries from nodes they
    // never contacted (in a network this small, everyone has talked to almost
    // everyone, so only some do).
    size_t reachable = 0;
    for (size_t i = 0; i < kNodes; ++i)
        if (net.nodes[i] && net.nodes[i]->stats().unsolicited_queries_seen > 0) ++reachable;
    std::fprintf(stderr, "    %zu nodes saw unsolicited queries\n", reachable);
    CHECK(reachable >= kNodes / 2);

    // Persistence: a node restarted from saved state rejoins without routers
    // and with the same id.
    const NodeId old_id = net.nodes[b]->id();
    const Bytes state = net.nodes[b]->save_state();
    net.restart(b, cfg);
    CHECK(!net.nodes[b]->load_state(state, net.now));
    CHECK(net.nodes[b]->id() == old_id);
    net.run_for(std::chrono::seconds(30));
    CHECK(net.nodes[b]->stats().nodes_good >= size_t{8});
    Lookup again;
    start_lookup(net, b, ih, again);
    CHECK(net.run_until([&] { return again.done; }, std::chrono::seconds(60)));
    CHECK(contains(again.peers, want_a));
}

}  // namespace

TEST(sim_ipv4_network_announce_and_get_peers) { run_scenario(false); }
TEST(sim_ipv6_network_announce_and_get_peers) { run_scenario(true); }
