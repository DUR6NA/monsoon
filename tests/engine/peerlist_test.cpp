#include "base/test.hpp"
#include "engine/peer_list.hpp"
#include "engine/stats.hpp"

using namespace mn;
using namespace mn::engine;

TEST(peer_list_candidates_and_backoff) {
    PeerList pl;
    TimePoint t0 = Clock::now();
    auto a = *Endpoint::parse("1.2.3.4:6881"), b = *Endpoint::parse("5.6.7.8:6881"), c = *Endpoint::parse("9.9.9.9:1");
    CHECK(pl.add(a, PeerSource::dht, t0));
    CHECK(pl.add(b, PeerSource::pex, t0));
    CHECK(!pl.add(b, PeerSource::tracker, t0));  // merged
    CHECK(!pl.add(Endpoint(IpAddress::v4(1, 1, 1, 1), 0), PeerSource::dht, t0));
    pl.add(c, PeerSource::incoming, t0);         // not connectable by default
    CHECK_EQ(pl.count_candidates(t0), 2);
    auto n = pl.next_candidate(t0);
    REQUIRE(n);
    CHECK(*n == b);  // PEX/tracker beats DHT
    pl.mark_attempt(b, t0);
    pl.mark_failed(b, FailReason::timeout, t0);
    CHECK(*pl.next_candidate(t0) == a);
    CHECK_EQ(pl.count_candidates(t0 + std::chrono::seconds(10)), 1);
    CHECK_EQ(pl.count_candidates(t0 + std::chrono::seconds(31)), 2);
    pl.mark_connected(a, t0);
    CHECK_EQ(pl.count_candidates(t0 + std::chrono::seconds(31)), 1);
    pl.mark_hashfail(a);
    pl.mark_hashfail(a);
    pl.mark_hashfail(a);
    CHECK_EQ(pl.banned(), size_t(1));
    CHECK_EQ(pl.from(PeerSource::pex), 1);
}

TEST(bep40_priority_symmetric) {
    auto a = *Endpoint::parse("123.213.32.10:1"), b = *Endpoint::parse("98.76.54.32:2");
    CHECK_EQ(PeerList::canonical_priority(a, b), PeerList::canonical_priority(b, a));
    // BEP 40 test vector: 123.213.32.10 and 98.76.54.32 -> 0xec2d7224
    CHECK_EQ(PeerList::canonical_priority(a, b), u32(0xec2d7224));
}

TEST(rate_meter) {
    RateMeter m(5);
    for (int s = 0; s < 10; ++s) {
        m.add(1000);
        m.tick();
    }
    CHECK(m.rate() > 999 && m.rate() < 1001);
    History h(3);
    h.push(1);
    h.push(2);
    h.push(3);
    h.push(4);
    auto v = h.values();
    REQUIRE(v.size() == 3);
    CHECK_EQ(v[0], 2.f);
    CHECK_EQ(v[2], 4.f);
}
