// Write tokens, BEP 33 bloom filters, the announce store and rate limiters.
#include <algorithm>
#include <array>
#include <cmath>

#include "base/test.hpp"
#include "dht/bloom.hpp"
#include "dht/peer_store.hpp"
#include "dht/rate_limit.hpp"
#include "dht/token.hpp"

using namespace mn;
using namespace mn::dht;

namespace {
const TimePoint kT0 = TimePoint{} + std::chrono::hours(1000);
IpAddress ip(std::string_view s) { return *IpAddress::parse(s); }
Endpoint ep(std::string_view s) { return *Endpoint::parse(s); }
Hash20 hash(u8 b) {
    Hash20 h;
    h.bytes.fill(b);
    return h;
}
}  // namespace

TEST(token_validation_and_rotation) {
    TokenManager tm;
    tm.tick(kT0);
    const Hash20 ih = hash(7);
    const std::string t = tm.make(ip("1.2.3.4"), ih);
    CHECK_EQ(t.size(), TokenManager::kTokenSize);
    CHECK(tm.check(t, ip("1.2.3.4"), ih));
    CHECK(!tm.check(t, ip("1.2.3.5"), ih));        // other IP
    CHECK(!tm.check(t, ip("1.2.3.4"), hash(8)));   // other torrent
    CHECK(!tm.check(t.substr(0, 4), ip("1.2.3.4"), ih));
    CHECK(!tm.check("", ip("1.2.3.4"), ih));
    // The same token is handed out until rotation.
    CHECK_EQ(tm.make(ip("1.2.3.4"), ih), t);

    tm.tick(kT0 + std::chrono::minutes(4));
    CHECK(tm.check(t, ip("1.2.3.4"), ih));
    tm.tick(kT0 + std::chrono::minutes(5));  // first rotation: previous secret still accepted
    CHECK(tm.check(t, ip("1.2.3.4"), ih));
    CHECK(tm.make(ip("1.2.3.4"), ih) != t);
    tm.tick(kT0 + std::chrono::minutes(10));  // second rotation: 10 minutes old, rejected
    CHECK(!tm.check(t, ip("1.2.3.4"), ih));

    // IPv6 and v4-mapped.
    const std::string t6 = tm.make(ip("2001:db8::1"), ih);
    CHECK(tm.check(t6, ip("2001:db8::1"), ih));
    CHECK(!tm.check(t6, ip("2001:db8::2"), ih));
    CHECK(tm.check(tm.make(ip("1.2.3.4"), ih), ip("::ffff:1.2.3.4"), ih));
}

TEST(bep33_bloom_test_vector) {
    // BEP 33: 192.0.2.0 - 192.0.2.255 and 2001:DB8:: - 2001:DB8::3E7 (inclusive).
    ScrapeBloom bf;
    for (int i = 0; i < 256; ++i) bf.insert(IpAddress::v4(192, 0, 2, static_cast<u8>(i)));
    for (int i = 0; i <= 0x3E7; ++i) {
        std::array<u8, 16> b{};
        b[0] = 0x20;
        b[1] = 0x01;
        b[2] = 0x0D;
        b[3] = 0xB8;
        b[14] = static_cast<u8>(i >> 8);
        b[15] = static_cast<u8>(i);
        bf.insert(IpAddress::v6(b));
    }
    CHECK(std::fabs(bf.estimate() - 1224.9308) < 0.001);
    const char* head = "F6C3F5EAA07FFD91BDE89F777F26FB2BFF37BDB8FB2BBAA2FD3DDDE7BACFFF75EE7CCBAE";
    std::string got;
    static const char* hexd = "0123456789ABCDEF";
    for (size_t i = 0; i < 36; ++i) {
        got += hexd[bf.span()[i] >> 4];
        got += hexd[bf.span()[i] & 15];
    }
    CHECK_EQ(got, std::string(head));
    std::string tail;
    for (size_t i = 252; i < 256; ++i) {
        tail += hexd[bf.span()[i] >> 4];
        tail += hexd[bf.span()[i] & 15];
    }
    CHECK_EQ(tail, std::string("FD8F72EF"));
}

TEST(bep33_bloom_estimates) {
    ScrapeBloom empty;
    CHECK(empty.empty());
    CHECK(empty.estimate() == 0.0);
    ScrapeBloom one;
    one.insert(ip("8.8.8.8"));
    CHECK_EQ(std::llround(one.estimate()), 1LL);
    one.insert(ip("8.8.8.8"));  // idempotent
    CHECK_EQ(std::llround(one.estimate()), 1LL);
    // Union of two nodes' filters estimates the union of the sets.
    ScrapeBloom a, b;
    for (int i = 0; i < 300; ++i) a.insert(IpAddress::v4(10, 0, static_cast<u8>(i >> 8), static_cast<u8>(i)));
    for (int i = 200; i < 500; ++i) b.insert(IpAddress::v4(10, 0, static_cast<u8>(i >> 8), static_cast<u8>(i)));
    a.merge(b);
    const double est = a.estimate();
    CHECK(est > 450 && est < 550);
    // Saturated filter stays finite.
    ScrapeBloom full = *ScrapeBloom::from_bytes(Bytes(ScrapeBloom::kBytes, 0xFF));
    CHECK(std::isfinite(full.estimate()));
    CHECK(full.estimate() > 7000);
    CHECK(!ScrapeBloom::from_bytes(Bytes(255, 0)));
}

TEST(peer_store_basics) {
    PeerStore st;
    const Hash20 ih = hash(1);
    CHECK(st.announce(ih, ep("1.1.1.1:100"), false, kT0));
    CHECK(st.announce(ih, ep("2.2.2.2:200"), true, kT0));
    CHECK(st.announce(ih, ep("1.1.1.1:101"), false, kT0));  // same IP: port replaced
    CHECK_EQ(st.peer_count(), size_t{2});
    CHECK_EQ(st.torrent_count(), size_t{1});
    auto peers = st.get(ih, 100, false);
    CHECK_EQ(peers.size(), size_t{2});
    CHECK(std::find(peers.begin(), peers.end(), ep("1.1.1.1:101")) != peers.end());
    auto noseed = st.get(ih, 100, true);
    REQUIRE(noseed.size() == 1);
    CHECK_EQ(noseed[0], ep("1.1.1.1:101"));
    CHECK(st.get(hash(2), 100, false).empty());

    ScrapeBloom seeds, peers_bf;
    REQUIRE(st.scrape(ih, seeds, peers_bf));
    CHECK_EQ(std::llround(seeds.estimate()), 1LL);
    CHECK_EQ(std::llround(peers_bf.estimate()), 1LL);
    CHECK(!st.scrape(hash(2), seeds, peers_bf));

    // Expiry.
    st.announce(ih, ep("3.3.3.3:300"), false, kT0 + std::chrono::minutes(20));
    st.expire(kT0 + std::chrono::minutes(31));
    CHECK_EQ(st.peer_count(), size_t{1});
    REQUIRE(st.scrape(ih, seeds, peers_bf));
    CHECK(seeds.empty());
    st.expire(kT0 + std::chrono::minutes(60));
    CHECK_EQ(st.peer_count(), size_t{0});
    CHECK_EQ(st.torrent_count(), size_t{0});
}

TEST(peer_store_caps) {
    PeerStoreLimits lim;
    lim.max_torrents = 3;
    lim.max_peers_per_torrent = 4;
    lim.max_total_peers = 10;
    PeerStore st(lim);
    // Per-torrent cap: the oldest peer is replaced.
    for (int i = 0; i < 6; ++i)
        st.announce(hash(1), Endpoint(IpAddress::v4(9, 9, 9, static_cast<u8>(i)), 1), false,
                    kT0 + std::chrono::seconds(i));
    CHECK_EQ(st.peer_count(), size_t{4});
    auto peers = st.get(hash(1), 10, false);
    CHECK(std::find(peers.begin(), peers.end(), Endpoint(IpAddress::v4(9, 9, 9, 0), 1)) == peers.end());
    CHECK(std::find(peers.begin(), peers.end(), Endpoint(IpAddress::v4(9, 9, 9, 5), 1)) != peers.end());
    // Sampling.
    CHECK_EQ(st.get(hash(1), 2, false).size(), size_t{2});
    // Torrent cap: the least popular torrent is dropped.
    st.announce(hash(2), ep("8.8.8.1:1"), false, kT0);
    st.announce(hash(2), ep("8.8.8.2:1"), false, kT0);
    st.announce(hash(3), ep("8.8.8.3:1"), false, kT0);
    CHECK_EQ(st.torrent_count(), size_t{3});
    st.announce(hash(4), ep("8.8.8.4:1"), false, kT0);
    CHECK_EQ(st.torrent_count(), size_t{3});
    CHECK(!st.contains(hash(3)));
    CHECK(st.contains(hash(4)));
    CHECK_EQ(st.peer_count(), size_t{7});
    // Total cap.
    for (int i = 0; i < 10; ++i) st.announce(hash(2), Endpoint(IpAddress::v4(7, 7, 7, static_cast<u8>(i)), 1), false, kT0);
    CHECK(st.peer_count() <= size_t{10});
}

TEST(rate_limiters) {
    TokenBucket b(10, 10);
    int ok = 0;
    for (int i = 0; i < 50; ++i) ok += b.try_take(kT0) ? 1 : 0;
    CHECK_EQ(ok, 10);
    CHECK(!b.try_take(kT0 + std::chrono::milliseconds(50)));
    CHECK(b.try_take(kT0 + std::chrono::milliseconds(150)));  // refilled 1.5 tokens
    CHECK(b.available(kT0 + std::chrono::seconds(100)) <= 10.0);

    SourceLimiter sl(5, std::chrono::seconds(60), 3);
    const IpAddress a = ip("1.1.1.1");
    for (int i = 0; i < 5; ++i) CHECK(sl.allow(a, kT0));
    CHECK(!sl.allow(a, kT0));  // 6th in the same second: blocked
    CHECK(!sl.allow(a, kT0 + std::chrono::seconds(30)));
    CHECK(sl.allow(ip("2.2.2.2"), kT0));
    CHECK_EQ(sl.blocked(kT0), size_t{1});
    CHECK(sl.allow(a, kT0 + std::chrono::seconds(61)));  // block expired
    // Memory cap: untracked sources are allowed.
    CHECK(sl.allow(ip("3.3.3.3"), kT0 + std::chrono::seconds(61)));
    CHECK(sl.allow(ip("4.4.4.4"), kT0 + std::chrono::seconds(61)));
    CHECK(sl.tracked() <= size_t{3});
}
