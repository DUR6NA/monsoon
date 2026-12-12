// Single-node protocol behaviour: answering queries, errors, storage, BEP 32/
// 33/42/43, rate limiting, callbacks, external IP, state persistence.
#include <algorithm>
#include <cmath>

#include "base/test.hpp"
#include "dht/node_id.hpp"
#include "dht_test_util.hpp"

using namespace mn;
using namespace mn::dht;
using namespace mn::dht::testing;

namespace {

Endpoint v6ep(size_t i) {
    std::array<u8, 16> b{0x20, 0x01, 0x0d, 0xb8, 0, 0, static_cast<u8>(i >> 8), static_cast<u8>(i)};
    b[15] = 1;
    return Endpoint(IpAddress::v6(b), 6881);
}

// Makes `n` remote nodes known and confirmed: each queries the node, then
// every query the node sends to them is answered.
std::vector<NodeInfo> populate(Harness& h, size_t n, bool v6 = false, size_t base = 0) {
    std::vector<NodeInfo> remotes;
    for (size_t i = 0; i < n; ++i) {
        NodeInfo r;
        r.id = random_node_id();
        r.ep = v6 ? v6ep(base + i) : Endpoint(IpAddress::v4(30, 0, static_cast<u8>(base + i), 1), 6881);
        h.deliver(r.ep, make_query(Method::ping, r.id, "p" + std::to_string(i)));
        remotes.push_back(r);
    }
    h.take();
    int quiet = 0;
    for (int round = 0; round < 400 && quiet < 30; ++round) {
        h.tick(std::chrono::milliseconds(500));
        bool any = false;
        for (Sent& s : h.take()) {
            if (s.msg.type != MessageType::query) continue;
            auto it = std::find_if(remotes.begin(), remotes.end(), [&](const NodeInfo& r) { return r.ep == s.to; });
            if (it == remotes.end()) continue;
            any = true;
            h.deliver(s.to, make_reply(s.msg, it->id));
        }
        quiet = any ? 0 : quiet + 1;
    }
    return remotes;
}

const Sent* find_sent(const std::vector<Sent>& v, const Endpoint& to) {
    for (const Sent& s : v)
        if (s.to == to) return &s;
    return nullptr;
}

}  // namespace

TEST(node_answers_ping_with_bep42_ip) {
    Harness h;
    const Endpoint from = ep("1.2.3.4:5000");
    const NodeId rid = random_node_id();
    CHECK(h.deliver(from, make_query(Method::ping, rid, "xy")));
    auto sent = h.take();
    REQUIRE(sent.size() == 1);
    CHECK_EQ(sent[0].to, from);
    const Message& r = sent[0].msg;
    CHECK(r.type == MessageType::response);
    CHECK_EQ(r.tid, std::string("xy"));
    CHECK(r.id == h.node->id());
    REQUIRE(r.ip.has_value());
    CHECK_EQ(*r.ip, from);
    CHECK_EQ(r.version, std::string("MN\x00\x01", 4));
    const Stats st = h.node->stats();
    CHECK_EQ(st.queries_in.ping, u64{1});
    CHECK_EQ(st.responses_out, u64{1});
    CHECK_EQ(st.incoming_queries_seen, u64{1});
    CHECK_EQ(st.unsolicited_queries_seen, u64{1});
    CHECK(st.last_incoming_query.has_value());
    CHECK_EQ(st.nodes_unconfirmed, size_t{1});  // the querier, until it answers our ping
}

TEST(node_error_replies) {
    Harness h;
    const Endpoint from = ep("1.2.3.4:5000");
    auto expect_error = [&](const Message& q, int code) {
        h.deliver(from, q);
        auto sent = h.take();
        REQUIRE(sent.size() == 1);
        CHECK(sent[0].msg.type == MessageType::error);
        CHECK_EQ(sent[0].msg.error_code, code);
        CHECK_EQ(sent[0].msg.tid, q.tid);
    };
    Message q = make_query(Method::ping, random_node_id());
    q.has_id = false;
    expect_error(q, 203);
    q = make_query(Method::unknown, random_node_id());
    q.method_name = "vote";
    expect_error(q, 204);
    expect_error(make_query(Method::find_node, random_node_id()), 203);  // no target
    expect_error(make_query(Method::get_peers, random_node_id()), 203);  // no info_hash
    q = make_query(Method::announce_peer, random_node_id());
    q.has_target = true;
    q.target = random_node_id();
    q.token = "bogus123";
    q.has_port = true;
    q.port = 1234;
    expect_error(q, 203);  // bad token
    CHECK(h.node->stats().errors_out == u64{5});
}

TEST(node_announce_store_and_scrape) {
    Harness h;
    const Hash20 ih = random_node_id();
    const Endpoint a = ep("1.1.1.1:6881"), b = ep("2.2.2.2:6881");
    const NodeId aid = random_node_id(), bid = random_node_id();

    Message gp = make_query(Method::get_peers, aid, "g1");
    gp.has_target = true;
    gp.target = ih;
    h.deliver(a, gp);
    auto sent = h.take();
    REQUIRE(sent.size() == 1);
    const std::string token = sent[0].msg.token;
    CHECK(!token.empty());
    CHECK(!sent[0].msg.values_present);
    CHECK(sent[0].msg.nodes_present);

    Message ann = make_query(Method::announce_peer, aid, "a1");
    ann.has_target = true;
    ann.target = ih;
    ann.token = token;
    ann.has_port = true;
    ann.port = 7000;
    h.deliver(a, ann);
    sent = h.take();
    REQUIRE(sent.size() == 1);
    CHECK(sent[0].msg.type == MessageType::response);
    CHECK_EQ(h.node->stats().announces_stored, u64{1});
    CHECK_EQ(h.node->stats().stored_peers, size_t{1});

    // A's token is useless from another address.
    ann.tid = "a2";
    h.deliver(b, ann);
    sent = h.take();
    REQUIRE(sent.size() == 1);
    CHECK(sent[0].msg.type == MessageType::error);

    // B sees A, plus BEP 33 filters when asking for a scrape.
    gp = make_query(Method::get_peers, bid, "g2");
    gp.has_target = true;
    gp.target = ih;
    gp.scrape = true;
    h.deliver(b, gp);
    sent = h.take();
    REQUIRE(sent.size() == 1);
    REQUIRE(sent[0].msg.values.size() == 1);
    CHECK_EQ(sent[0].msg.values[0], ep("1.1.1.1:7000"));
    REQUIRE(sent[0].msg.bf_peers && sent[0].msg.bf_seeds);
    CHECK_EQ(std::llround(sent[0].msg.bf_peers->estimate()), 1LL);
    CHECK(sent[0].msg.bf_seeds->empty());

    // A re-announces as a seed using implied_port: stored with its UDP port.
    ann = make_query(Method::announce_peer, aid, "a3");
    ann.has_target = true;
    ann.target = ih;
    ann.token = token;
    ann.implied_port = true;
    ann.seed = true;
    h.deliver(a, ann);
    h.take();
    gp.tid = "g3";
    gp.noseed = true;
    h.deliver(b, gp);
    sent = h.take();
    REQUIRE(sent.size() == 1);
    CHECK(sent[0].msg.values.empty());  // the only peer is now a seed
    REQUIRE(sent[0].msg.bf_seeds.has_value());
    CHECK_EQ(std::llround(sent[0].msg.bf_seeds->estimate()), 1LL);
    gp.tid = "g4";
    gp.noseed = false;
    h.deliver(b, gp);
    sent = h.take();
    REQUIRE(sent[0].msg.values.size() == 1);
    CHECK_EQ(sent[0].msg.values[0], ep("1.1.1.1:6881"));
}

TEST(node_find_node_returns_confirmed_closest) {
    Harness h;
    auto remotes = populate(h, 30);
    const Stats st = h.node->stats();
    CHECK(st.nodes_good >= size_t{25});
    CHECK_EQ(st.nodes_unconfirmed, size_t{0});

    const NodeId target = random_node_id();
    Message fn = make_query(Method::find_node, random_node_id(), "fn");
    fn.has_target = true;
    fn.target = target;
    h.deliver(ep("9.9.9.9:1"), fn);
    auto sent = h.take();
    REQUIRE(sent.size() == 1);
    const Message& r = sent[0].msg;
    CHECK(r.nodes_present);
    CHECK(!r.nodes6_present);
    CHECK_EQ(r.nodes.size(), size_t{8});
    for (size_t i = 1; i < r.nodes.size(); ++i) CHECK(closer(r.nodes[i - 1].id, r.nodes[i].id, target));
    for (const NodeInfo& n : r.nodes) {
        auto it = std::find_if(remotes.begin(), remotes.end(), [&](const NodeInfo& x) { return x.id == n.id; });
        REQUIRE(it != remotes.end());
        CHECK_EQ(it->ep, n.ep);
    }
    // BEP 32 "want": n6 from a v4 node without an IPv6 sibling is empty but present.
    fn.tid = "f2";
    fn.want_v6 = true;
    h.deliver(ep("9.9.9.9:1"), fn);
    sent = h.take();
    REQUIRE(sent.size() == 1);
    CHECK(sent[0].msg.nodes6_present);
    CHECK(sent[0].msg.nodes6.empty());
    CHECK(!sent[0].msg.nodes_present);
}

TEST(node_bep32_want_from_other_family) {
    Harness h4;
    Config c6;
    c6.family = IpAddress::Family::v6;
    Harness h6(c6);
    populate(h4, 12);
    populate(h6, 12, true);
    h4.node->set_other_family(h6.node.get());
    h6.node->set_other_family(h4.node.get());

    Message fn = make_query(Method::find_node, random_node_id(), "w1");
    fn.has_target = true;
    fn.target = random_node_id();
    fn.want_v4 = fn.want_v6 = true;
    h4.deliver(ep("9.9.9.9:1"), fn);
    auto sent = h4.take();
    REQUIRE(sent.size() == 1);
    CHECK_EQ(sent[0].msg.nodes.size(), size_t{8});
    CHECK_EQ(sent[0].msg.nodes6.size(), size_t{8});
    for (const NodeInfo& n : sent[0].msg.nodes6) CHECK(n.ep.is_v6());

    // An IPv6 node answers with nodes6 by default.
    fn.want_v4 = fn.want_v6 = false;
    h6.deliver(v6ep(999), fn);
    sent = h6.take();
    REQUIRE(sent.size() == 1);
    CHECK(sent[0].msg.nodes6_present);
    CHECK(!sent[0].msg.nodes_present);
    CHECK_EQ(sent[0].msg.nodes6.size(), size_t{8});
    h4.node->set_other_family(nullptr);
    h6.node->set_other_family(nullptr);
}

TEST(node_bep43_read_only) {
    Config cfg;
    cfg.read_only = true;
    Harness h(cfg);
    h.deliver(ep("1.2.3.4:5000"), make_query(Method::ping, random_node_id()));
    CHECK(h.take().empty());  // read-only nodes do not answer
    CHECK_EQ(h.node->stats().incoming_queries_seen, u64{1});
    h.node->add_node(ep("5.6.7.8:6881"), h.now);
    h.tick();
    auto sent = h.take();
    REQUIRE(sent.size() == 1);
    CHECK(sent[0].msg.read_only);  // our queries carry "ro": 1

    // A normal node answers read-only queriers but keeps them out of its table.
    Harness n;
    Message q = make_query(Method::ping, random_node_id());
    q.read_only = true;
    n.deliver(ep("1.2.3.4:5000"), q);
    CHECK_EQ(n.take().size(), size_t{1});
    CHECK_EQ(n.node->stats().nodes_unconfirmed, size_t{0});
    q.read_only = false;
    n.deliver(ep("1.2.3.5:5000"), q);
    CHECK_EQ(n.node->stats().nodes_unconfirmed, size_t{1});
}

TEST(node_ipv6_rejects_v4_mapped_sources) {
    Config c6;
    c6.family = IpAddress::Family::v6;
    Harness h(c6);
    CHECK(!h.deliver(ep("[::ffff:1.2.3.4]:6881"), make_query(Method::ping, random_node_id())));
    CHECK(h.take().empty());
    CHECK(h.deliver(ep("[2001:db8::5]:6881"), make_query(Method::ping, random_node_id())));
    auto sent = h.take();
    REQUIRE(sent.size() == 1);
    REQUIRE(sent[0].msg.ip.has_value());
    CHECK_EQ(*sent[0].msg.ip, ep("[2001:db8::5]:6881"));  // 18-byte compact "ip"
}

TEST(node_drops_bad_datagrams) {
    Harness h;
    const NodeId rid = random_node_id();
    // Port 0 / broadcast sources: KRPC, but dropped.
    CHECK(h.deliver(ep("1.2.3.4:0"), make_query(Method::ping, rid)));
    CHECK(h.deliver(ep("255.255.255.255:1"), make_query(Method::ping, rid)));
    CHECK(h.take().empty());
    // Not ours: wrong family, not a dictionary, broken bencoding.
    CHECK(!h.deliver(ep("[2001:db8::1]:1"), make_query(Method::ping, rid)));
    CHECK(!h.node->on_packet(ep("1.2.3.4:1"), as_bytes("\x41\x02garbage"), h.now));
    CHECK(!h.node->on_packet(ep("1.2.3.4:1"), as_bytes("d1:t2:aa1:y1:q"), h.now));
    CHECK(!h.node->on_packet(ep("1.2.3.4:1"), ByteSpan{}, h.now));
    // Our own id: a reflection, never answered.
    h.deliver(ep("1.2.3.4:1"), make_query(Method::ping, h.node->id()));
    CHECK(h.take().empty());
    // Replies matching no query, from the wrong address, or claiming our id.
    Message r = make_reply(make_query(Method::ping, rid, "zzzz"), rid);
    CHECK(h.deliver(ep("1.2.3.4:1"), r));
    h.node->add_node(ep("5.6.7.8:6881"), h.now);
    h.tick();
    auto sent = h.take();
    REQUIRE(sent.size() == 1);
    Message reply = make_reply(sent[0].msg, rid);
    h.deliver(ep("5.6.7.9:6881"), reply);  // spoofed source
    CHECK_EQ(h.node->stats().responses_in, u64{0});
    h.deliver(ep("5.6.7.8:6881"), reply);
    CHECK_EQ(h.node->stats().responses_in, u64{1});
    h.deliver(ep("5.6.7.8:6881"), reply);  // duplicate
    CHECK_EQ(h.node->stats().responses_in, u64{1});
    const Stats st = h.node->stats();
    CHECK(st.dropped_malformed >= u64{3});
    CHECK(st.dropped_unexpected >= u64{3});
    CHECK_EQ(st.outstanding_queries, size_t{0});
}

TEST(node_rate_limits_sources) {
    Harness h;
    const NodeId rid = random_node_id();
    for (int i = 0; i < 50; ++i) h.deliver(ep("1.2.3.4:5000"), make_query(Method::ping, rid, "r" + std::to_string(i)));
    CHECK(h.take().size() <= size_t{10});
    CHECK(h.node->stats().dropped_rate_limited >= u64{40});
    h.deliver(ep("1.2.3.5:5000"), make_query(Method::ping, random_node_id()));
    CHECK_EQ(h.take().size(), size_t{1});
    // Still blocked a minute later.
    h.now += std::chrono::seconds(60);
    h.deliver(ep("1.2.3.4:5000"), make_query(Method::ping, rid));
    CHECK(h.take().empty());

    Config cfg;
    cfg.max_responses_per_second = 20;
    Harness g(cfg);
    for (int i = 0; i < 100; ++i)
        g.deliver(Endpoint(IpAddress::v4(40, 0, 0, static_cast<u8>(i + 1)), 1), make_query(Method::ping, random_node_id()));
    CHECK(g.take().size() <= size_t{20});
}

TEST(node_callbacks_are_deferred_and_cancellable) {
    Harness h;
    int done = 0;
    LookupResult res;
    h.node->get_peers(random_node_id(), h.now, {}, [&](const LookupResult& r) {
        ++done;
        res = r;
    });
    CHECK_EQ(done, 0);  // never from inside get_peers
    h.tick();
    CHECK_EQ(done, 1);
    CHECK(res.no_nodes);
    h.tick();
    CHECK_EQ(done, 1);

    int cancelled_calls = 0;
    const u64 id = h.node->get_peers(random_node_id(), h.now, [&](const std::vector<Endpoint>&) { ++cancelled_calls; },
                                     [&](const LookupResult&) { ++cancelled_calls; });
    CHECK(id != 0);
    h.node->cancel(id);
    h.node->cancel(id);
    h.node->cancel(123456);
    h.tick();
    CHECK_EQ(cancelled_calls, 0);

    // A callback may destroy the node.
    h.node->get_peers(random_node_id(), h.now, {}, [&](const LookupResult&) { h.node.reset(); });
    h.node->get_peers(random_node_id(), h.now, {}, [&](const LookupResult&) { CHECK(false); });
    h.now += std::chrono::seconds(1);
    h.node->tick(h.now);
    CHECK(h.node == nullptr);
}

TEST(node_lookup_announce_messages) {
    // A scripted swarm answers the node's queries: all remotes know each other.
    Harness h;
    auto remotes = populate(h, 24);
    const Hash20 ih = random_node_id();
    std::vector<Endpoint> got;
    LookupResult res;
    bool finished = false;
    AnnounceOptions ao;
    ao.announce = true;
    ao.port = 7777;
    ao.seed = true;
    h.node->get_peers(
        ih, h.now, [&](const std::vector<Endpoint>& p) { got.insert(got.end(), p.begin(), p.end()); },
        [&](const LookupResult& r) {
            res = r;
            finished = true;
        },
        ao);
    std::vector<Sent> announces;
    for (int round = 0; round < 100 && !finished; ++round) {
        for (Sent& s : h.take()) {
            auto it = std::find_if(remotes.begin(), remotes.end(), [&](const NodeInfo& r) { return r.ep == s.to; });
            if (it == remotes.end() || s.msg.type != MessageType::query) continue;
            if (s.msg.method == Method::announce_peer) {
                announces.push_back(s);
                continue;
            }
            Message r = make_reply(s.msg, it->id);
            if (s.msg.method == Method::get_peers) {
                CHECK(s.msg.scrape);
                CHECK(s.msg.noseed);  // seeds don't want seeds
                r.token = "tok" + std::to_string(it - remotes.begin());
                r.values.push_back(Endpoint(IpAddress::v4(50, 0, 0, static_cast<u8>(it - remotes.begin())), 4000));
                ScrapeBloom bf;
                bf.insert(IpAddress::v4(50, 0, 0, 1));
                r.bf_peers = bf;
            }
            h.deliver(s.to, r);
        }
        h.tick(std::chrono::milliseconds(200));
    }
    REQUIRE(finished);
    for (Sent& s : h.take())
        if (s.msg.method == Method::announce_peer) announces.push_back(s);
    CHECK(res.responses >= size_t{8});
    CHECK_EQ(res.peers_found, got.size());
    CHECK(got.size() >= size_t{8});
    CHECK_EQ(res.scrape_peers, u64{1});
    CHECK_EQ(res.announced_to, size_t{8});
    REQUIRE(announces.size() == 8);
    for (const Sent& a : announces) {
        CHECK(a.msg.has_target && a.msg.target == ih);
        CHECK_EQ(a.msg.port, u16{7777});
        CHECK(a.msg.seed);
        CHECK(!a.msg.implied_port);
        auto it = std::find_if(remotes.begin(), remotes.end(), [&](const NodeInfo& r) { return r.ep == a.to; });
        REQUIRE(it != remotes.end());
        CHECK_EQ(a.msg.token, "tok" + std::to_string(it - remotes.begin()));
    }
    // Announces go to the 8 remotes closest to the info-hash.
    std::vector<NodeInfo> sorted = remotes;
    std::sort(sorted.begin(), sorted.end(), [&](const NodeInfo& a, const NodeInfo& b) { return closer(a.id, b.id, ih); });
    for (size_t i = 0; i < 8; ++i) CHECK(find_sent(announces, sorted[i].ep) != nullptr);
}

TEST(node_external_ip_and_bep42_id) {
    Harness h;
    const NodeId before = h.node->id();
    h.node->set_external_ip(*IpAddress::parse("192.168.1.10"), h.now);  // not global: ignored
    CHECK(h.node->id() == before);
    CHECK(!h.node->stats().external_ip);
    const IpAddress ext = *IpAddress::parse("124.31.75.21");
    h.node->set_external_ip(ext, h.now);
    CHECK(bep42_id_matches(h.node->id(), ext));
    CHECK(h.node->stats().node_id_verified);
    const NodeId bep42 = h.node->id();
    h.node->set_external_ip(ext, h.now);  // no change when already conforming
    CHECK(h.node->id() == bep42);

    // Learning the address from what nodes report back.
    Harness v;
    std::vector<IpAddress> learned;
    v.node->set_external_ip_callback([&](const IpAddress& ip) { learned.push_back(ip); });
    for (int i = 0; i < 12; ++i) v.node->add_node(Endpoint(IpAddress::v4(60, 0, static_cast<u8>(i), 1), 6881), v.now);
    const Endpoint reported = ep("99.88.77.66:6881");
    for (int round = 0; round < 10; ++round) {
        v.tick();
        for (Sent& s : v.take()) {
            if (s.msg.type != MessageType::query) continue;
            Message r = make_reply(s.msg, random_node_id());
            r.ip = reported;
            v.deliver(s.to, r);
        }
    }
    REQUIRE(learned.size() == 1);
    CHECK_EQ(learned[0], reported.addr);
    CHECK(v.node->stats().external_ip == reported.addr);
    CHECK(bep42_id_matches(v.node->id(), reported.addr));
}

TEST(node_save_and_load_state) {
    Harness h;
    auto remotes = populate(h, 20);
    const Bytes state = h.node->save_state();
    Harness r;
    CHECK(!r.node->load_state(state, r.now));
    CHECK(r.node->id() == h.node->id());
    r.tick();
    // The restored nodes are used to bootstrap.
    auto sent = r.take();
    size_t to_saved = 0;
    for (const Sent& s : sent) {
        CHECK(s.msg.method == Method::find_node);
        if (std::any_of(remotes.begin(), remotes.end(), [&](const NodeInfo& n) { return n.ep == s.to; })) ++to_saved;
    }
    CHECK(to_saved >= size_t{3});

    // A saved id that contradicts a known external IP is not restored.
    Harness x;
    x.node->set_external_ip(*IpAddress::parse("8.8.8.8"), x.now);
    const NodeId xid = x.node->id();
    CHECK(!x.node->load_state(state, x.now));
    CHECK(x.node->id() == xid);

    CHECK(r.node->load_state(as_bytes("not bencode"), r.now).code == Errc::protocol_error);
    CHECK(r.node->load_state(as_bytes("le"), r.now).code == Errc::protocol_error);
    CHECK(!r.node->load_state(as_bytes("d2:id3:abc5:nodes5:shorte"), r.now));  // tolerated, ignored
}

TEST(node_reachability_and_timeouts) {
    Harness h;
    h.node->add_node(ep("7.7.7.7:6881"), h.now);
    h.tick();
    CHECK_EQ(h.take().size(), size_t{1});
    // A query from an address we contacted is not proof of reachability.
    h.deliver(ep("7.7.7.7:6881"), make_query(Method::ping, random_node_id()));
    CHECK_EQ(h.node->stats().incoming_queries_seen, u64{1});
    CHECK_EQ(h.node->stats().unsolicited_queries_seen, u64{0});
    h.deliver(ep("8.8.8.8:6881"), make_query(Method::ping, random_node_id()));
    CHECK_EQ(h.node->stats().unsolicited_queries_seen, u64{1});
    // Nothing is ever answered: every query times out.
    for (int i = 0; i < 15; ++i) h.tick();
    const Stats st = h.node->stats();
    CHECK(st.timeouts >= u64{1});
    CHECK_EQ(st.responses_in, u64{0});
    CHECK_EQ(st.queries_out.total(), st.timeouts + st.outstanding_queries);
    for (int i = 0; i < 15; ++i) h.tick();
    CHECK_EQ(h.node->stats().nodes_unconfirmed, size_t{0});  // never-answering nodes are dropped
}
