// Routing table: splitting, replacement caches, eviction, the node model,
// BEP 42 preference/enforcement and IP restrictions.
#include <algorithm>

#include "base/random.hpp"
#include "base/test.hpp"
#include "dht/routing_table.hpp"

using namespace mn;
using namespace mn::dht;

namespace {

const TimePoint kT0 = TimePoint{} + std::chrono::hours(1000);
constexpr auto kResp = RoutingTable::Contact::response;
constexpr auto kQuery = RoutingTable::Contact::query;
using Add = RoutingTable::AddResult;

// Global addresses, each in its own /24.
Endpoint gep(int i) { return Endpoint(IpAddress::v4(20, static_cast<u8>(i >> 8), static_cast<u8>(i & 255), 1), 6881); }

RoutingConfig plain() {
    RoutingConfig c;
    c.extended = false;
    return c;
}

NodeId far_from(const NodeId& self) { return random_id_with_prefix(self, 0, true); }

// A table whose bucket 0 is full with 8 far nodes and is no longer the last
// bucket (so further far nodes go to the replacement cache).
std::vector<NodeId> fill_far_bucket(RoutingTable& t, const NodeId& self, int base = 0) {
    std::vector<NodeId> ids;
    for (int i = 0; i < 8; ++i) {
        ids.push_back(far_from(self));
        CHECK(t.heard_from(ids.back(), gep(base + i), kResp, kT0) == Add::added);
    }
    CHECK(t.heard_from(random_id_with_prefix(self, 3, true), gep(base + 50), kResp, kT0) == Add::added);
    CHECK(t.num_buckets() >= size_t{2});
    return ids;
}

}  // namespace

TEST(routing_table_split_and_replacement) {
    const NodeId self = random_node_id();
    RoutingTable t(self, plain());
    for (int i = 0; i < 8; ++i) CHECK(t.heard_from(far_from(self), gep(i), kResp, kT0) == Add::added);
    CHECK_EQ(t.num_buckets(), size_t{1});
    CHECK_EQ(t.size(), size_t{8});
    // The only bucket is full: it splits, but far nodes still belong to bucket 0.
    CHECK(t.heard_from(far_from(self), gep(8), kResp, kT0) == Add::replacement);
    CHECK_EQ(t.num_buckets(), size_t{2});
    CHECK_EQ(t.bucket_live_size(0), size_t{8});
    CHECK_EQ(t.bucket_replacement_size(0), size_t{1});
    const NodeId close = random_id_with_prefix(self, 5, true);
    CHECK(t.heard_from(close, gep(9), kResp, kT0) == Add::added);
    CHECK_EQ(t.bucket_index(close), size_t{1});
    // Nodes ever closer to us deepen the table; every bucket respects k.
    for (int i = 0; i < 120; ++i) t.heard_from(random_id_with_prefix(self, 1 + i % 24, true), gep(100 + i), kResp, kT0);
    CHECK(t.num_buckets() > size_t{8});
    for (size_t b = 0; b < t.num_buckets(); ++b) {
        CHECK(t.bucket_live_size(b) <= size_t{8});
        CHECK(t.bucket_replacement_size(b) <= size_t{8});
    }
    // Our own id is never inserted.
    CHECK(t.heard_from(self, gep(999), kResp, kT0) == Add::rejected);

    // Query-only (possibly spoofed) contacts never split buckets.
    RoutingTable q(self, plain());
    for (int i = 0; i < 8; ++i) CHECK(q.heard_from(far_from(self), gep(300 + i), kQuery, kT0) == Add::added);
    CHECK(q.heard_from(random_id_with_prefix(self, 40, true), gep(320), kQuery, kT0) == Add::replacement);
    CHECK_EQ(q.num_buckets(), size_t{1});
    CHECK(q.heard_from(random_id_with_prefix(self, 40, true), gep(321), kResp, kT0) == Add::added);
    CHECK(q.num_buckets() > size_t{1});
    // Re-hearing a known node is an update.
    CHECK(t.heard_from(close, gep(9), kQuery, kT0) == Add::updated);
}

TEST(routing_table_extended_buckets) {
    const NodeId self = random_node_id();
    RoutingTable t(self, RoutingConfig{});
    CHECK_EQ(t.bucket_limit(0), size_t{128});
    CHECK_EQ(t.bucket_limit(1), size_t{64});
    CHECK_EQ(t.bucket_limit(2), size_t{32});
    CHECK_EQ(t.bucket_limit(3), size_t{16});
    CHECK_EQ(t.bucket_limit(4), size_t{8});
    for (int i = 0; i < 128; ++i) CHECK(t.heard_from(far_from(self), gep(i), kResp, kT0) == Add::added);
    CHECK_EQ(t.num_buckets(), size_t{1});
    CHECK(t.heard_from(far_from(self), gep(500), kResp, kT0) == Add::replacement);
    CHECK_EQ(t.num_buckets(), size_t{2});
    CHECK_EQ(t.bucket_live_size(0), size_t{128});
}

TEST(routing_table_eviction_via_replacement_cache) {
    const NodeId self = random_node_id();
    RoutingTable t(self, plain());
    std::vector<NodeId> ids = fill_far_bucket(t, self);
    const NodeId r1 = far_from(self), r2 = far_from(self);
    CHECK(t.heard_from(r1, gep(20), kResp, kT0) == Add::replacement);
    CHECK(t.heard_from(r2, gep(21), kResp, kT0 + std::chrono::seconds(1)) == Add::replacement);
    CHECK_EQ(t.bucket_replacement_size(0), size_t{2});

    // A failure with a mismatching endpoint is ignored.
    for (int i = 0; i < 3; ++i) t.node_failed(ids[1], gep(99), kT0);
    CHECK(t.find(ids[1]) != nullptr);
    // One timeout: questionable, kept. Two: bad, replaced by the freshest replacement.
    t.node_failed(ids[0], gep(0), kT0);
    REQUIRE(t.find(ids[0]) != nullptr);
    CHECK_EQ(t.find(ids[0])->fail_count, u8{1});
    CHECK(!t.find(ids[0])->good(kT0));
    t.node_failed(ids[0], gep(0), kT0);
    CHECK(t.find(ids[0]) == nullptr);
    CHECK_EQ(t.bucket_live_size(0), size_t{8});
    CHECK_EQ(t.bucket_replacement_size(0), size_t{1});
    CHECK(t.find(r2) != nullptr);
    // A response resets the failure count.
    t.node_failed(ids[2], gep(2), kT0);
    t.heard_from(ids[2], gep(2), kResp, kT0);
    CHECK_EQ(t.find(ids[2])->fail_count, u8{0});
    // Without replacements a confirmed node survives a few timeouts, then goes.
    t.node_failed(r2, gep(21), kT0);
    t.node_failed(r2, gep(21), kT0);
    CHECK(t.find(r2) == nullptr);  // r1 took its place
    CHECK_EQ(t.bucket_replacement_size(0), size_t{0});
    for (int i = 0; i < 4; ++i) t.node_failed(ids[3], gep(3), kT0);
    CHECK(t.find(ids[3]) != nullptr);
    t.node_failed(ids[3], gep(3), kT0);
    CHECK(t.find(ids[3]) == nullptr);
    // A free slot is filled; once full again, a newcomer replaces a bad node.
    CHECK(t.heard_from(far_from(self), gep(30), kResp, kT0) == Add::added);
    t.node_failed(ids[4], gep(4), kT0);
    t.node_failed(ids[4], gep(4), kT0);  // bad but kept (no replacement)
    CHECK(t.find(ids[4]) != nullptr);
    CHECK(t.heard_from(far_from(self), gep(31), kResp, kT0) == Add::added);
    CHECK(t.find(ids[4]) == nullptr);
    CHECK_EQ(t.bucket_live_size(0), size_t{8});
}

TEST(routing_table_node_model_and_pings) {
    const NodeId self = random_node_id();
    RoutingTable t(self, plain());
    // A node that only queried us is unconfirmed: pinged once, removed on timeout.
    const NodeId a = far_from(self);
    CHECK(t.heard_from(a, gep(1), kQuery, kT0) == Add::added);
    CHECK_EQ(t.counts(kT0).unconfirmed, size_t{1});
    auto p = t.next_ping(kT0);
    REQUIRE(p.has_value());
    CHECK(p->id == a);
    t.mark_pinged(a, kT0);
    CHECK(!t.next_ping(kT0).has_value());
    t.node_failed(a, gep(1), kT0);
    CHECK(t.find(a) == nullptr);

    // Confirmed by a response: good for 15 minutes, then questionable.
    const NodeId b = far_from(self);
    t.heard_from(b, gep(2), kQuery, kT0);
    t.heard_from(b, gep(2), kResp, kT0 + std::chrono::seconds(1));
    CHECK_EQ(t.counts(kT0 + std::chrono::seconds(2)).good, size_t{1});
    CHECK(!t.next_ping(kT0 + std::chrono::minutes(10)).has_value());
    const TimePoint later = kT0 + std::chrono::minutes(16);
    CHECK_EQ(t.counts(later).questionable, size_t{1});
    p = t.next_ping(later);
    REQUIRE(p.has_value());
    CHECK(p->id == b);
    t.mark_pinged(b, later);
    CHECK(!t.next_ping(later + std::chrono::seconds(30)).has_value());
    CHECK(t.next_ping(later + std::chrono::seconds(61)).has_value());
    // BEP 5: a node that responded before and queried us recently is good.
    t.heard_from(b, gep(2), kQuery, kT0 + std::chrono::minutes(20));
    CHECK_EQ(t.counts(kT0 + std::chrono::minutes(21)).good, size_t{1});
    CHECK(!t.next_ping(kT0 + std::chrono::minutes(21)).has_value());
}

TEST(routing_table_ip_restrictions) {
    const NodeId self = random_node_id();
    RoutingTable t(self, RoutingConfig{});
    const Endpoint a_ep = *Endpoint::parse("1.2.3.4:1000");
    CHECK(t.heard_from(far_from(self), a_ep, kResp, kT0) == Add::added);
    // Same IP, other port: one node per IP.
    CHECK(t.heard_from(far_from(self), *Endpoint::parse("1.2.3.4:2000"), kResp, kT0) == Add::rejected);
    // Same /24 in the same bucket.
    CHECK(t.heard_from(far_from(self), *Endpoint::parse("1.2.3.99:1000"), kResp, kT0) == Add::rejected);
    // Private addresses are exempt (several nodes on one LAN host).
    CHECK(t.heard_from(far_from(self), *Endpoint::parse("192.168.1.1:1000"), kResp, kT0) == Add::added);
    CHECK(t.heard_from(far_from(self), *Endpoint::parse("192.168.1.1:2000"), kResp, kT0) == Add::added);

    RoutingConfig open;
    open.restrict_ips = false;
    RoutingTable u(self, open);
    CHECK(u.heard_from(far_from(self), a_ep, kResp, kT0) == Add::added);
    CHECK(u.heard_from(far_from(self), *Endpoint::parse("1.2.3.4:2000"), kResp, kT0) == Add::added);
}

TEST(routing_table_endpoint_id_changes) {
    const NodeId self = random_node_id();
    RoutingTable t(self, plain());
    const NodeId a = far_from(self), b = far_from(self);
    CHECK(t.heard_from(a, gep(1), kResp, kT0) == Add::added);
    // An unauthenticated query claiming a new id for a working endpoint is ignored...
    CHECK(t.heard_from(b, gep(1), kQuery, kT0) == Add::rejected);
    CHECK(t.find(a) != nullptr);
    // ...but a response (matched to our query) means the node restarted with a new id.
    CHECK(t.heard_from(b, gep(1), kResp, kT0) == Add::added);
    CHECK(t.find(a) == nullptr);
    CHECK(t.find(b) != nullptr);
    // A known id at a new address is only accepted once the old one stopped working.
    CHECK(t.heard_from(b, gep(2), kResp, kT0) == Add::rejected);
    t.node_failed(b, gep(1), kT0);
    CHECK(t.heard_from(b, gep(2), kResp, kT0) == Add::updated);
    CHECK_EQ(t.find(b)->ep, gep(2));
}

TEST(routing_table_bep42_preference_and_enforcement) {
    const NodeId self = random_node_id();
    RoutingTable t(self, plain());
    fill_far_bucket(t, self);  // unverified random ids at public IPs
    auto verified_far = [&](int i, Endpoint& ep) {
        for (;;) {
            ep = Endpoint(IpAddress::v4(30, 0, static_cast<u8>(i), static_cast<u8>(random_u32() | 1)), 6881);
            NodeId id = bep42_node_id(ep.addr);
            if (common_prefix_bits(self, id) == 0) return id;
        }
    };
    Endpoint vep;
    const NodeId v = verified_far(1, vep);
    CHECK(t.heard_from(v, vep, kResp, kT0) == Add::added);
    REQUIRE(t.find(v) != nullptr);
    CHECK(t.find(v)->verified);
    CHECK_EQ(t.bucket_live_size(0), size_t{8});
    CHECK_EQ(t.bucket_replacement_size(0), size_t{1});  // the displaced unverified node
    // An unconfirmed (query-only) verified node does not displace anyone.
    Endpoint vep2;
    const NodeId v2 = verified_far(2, vep2);
    CHECK(t.heard_from(v2, vep2, kQuery, kT0) == Add::replacement);

    RoutingConfig strict = plain();
    strict.enforce_node_id = true;
    RoutingTable s(self, strict);
    CHECK(s.heard_from(far_from(self), gep(1), kResp, kT0) == Add::rejected);
    CHECK(s.heard_from(v, vep, kResp, kT0) == Add::added);
    CHECK(s.heard_from(far_from(self), *Endpoint::parse("10.0.0.1:1"), kResp, kT0) == Add::added);  // exempt
}

TEST(routing_table_closest_and_refresh) {
    const NodeId self = random_node_id();
    RoutingTable t(self, plain());
    std::vector<NodeId> confirmed;
    for (int i = 0; i < 60; ++i) {
        const NodeId id = random_id_with_prefix(self, i % 12, true);
        const bool resp = i % 3 != 0;
        if (t.heard_from(id, gep(i), resp ? kResp : kQuery, kT0) != Add::rejected && resp) confirmed.push_back(id);
    }
    const NodeId target = random_node_id();
    auto all = t.closest(target, 8, RoutingTable::Filter::alive);
    CHECK_EQ(all.size(), size_t{8});
    for (size_t i = 1; i < all.size(); ++i) CHECK(closer(all[i - 1].id, all[i].id, target));
    // Nothing closer was left out.
    for (const NodeEntry& e : t.entries(false)) {
        bool listed = std::any_of(all.begin(), all.end(), [&](const NodeInfo& n) { return n.id == e.id; });
        if (!listed) CHECK(!closer(e.id, all.back().id, target));
    }
    for (const NodeInfo& n : t.closest(target, 100, RoutingTable::Filter::confirmed)) CHECK(t.find(n.id)->confirmed);

    // Refresh: nothing is due right after activity; after 15 minutes every bucket is.
    CHECK(!t.bucket_to_refresh(kT0).has_value());
    const TimePoint later = kT0 + std::chrono::minutes(16);
    auto b = t.bucket_to_refresh(later);
    REQUIRE(b.has_value());
    const NodeId rt = t.refresh_target(*b);
    if (*b + 1 < t.num_buckets()) CHECK_EQ(t.bucket_index(rt), *b);
    else CHECK(t.bucket_index(rt) == *b);
    t.mark_refreshed(*b, later);
    auto next = t.bucket_to_refresh(later);
    CHECK(!next || *next != *b);
}

TEST(routing_table_restore_under_new_id) {
    const NodeId self = random_node_id();
    RoutingTable t(self, plain());
    for (int i = 0; i < 40; ++i) t.heard_from(random_id_with_prefix(self, i % 6, true), gep(i), kResp, kT0);
    const size_t before = t.size();
    const NodeId other = random_node_id();
    RoutingTable u(other, plain());
    for (const NodeEntry& e : t.entries(true)) u.restore(e, kT0);
    CHECK(u.size() > 0);
    CHECK(u.size() <= before + t.counts(kT0).replacements);
    for (const NodeEntry& e : u.entries(false)) CHECK(e.confirmed);
    CHECK(u.size_estimate() > 0);
}
