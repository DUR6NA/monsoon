#include "base/strings.hpp"
#include "base/test.hpp"
#include "tracker/lsd.hpp"

using namespace mn;
using namespace mn::tracker;

namespace {

Hash20 ih(u8 seed) {
    Hash20 h;
    for (u8 i = 0; i < 20; ++i) h.bytes[i] = static_cast<u8>(seed * 7 + i);
    return h;
}

struct Datagram {
    Endpoint to;
    std::string data;
};

}  // namespace

TEST(lsd_message_format_and_parse) {
    std::vector<Hash20> hs{ih(1), ih(2)};
    std::string m = Lsd::build_message(Lsd::multicast_v4(), 6881, hs, "abc123");
    CHECK(starts_with(m, "BT-SEARCH * HTTP/1.1\r\nHost: 239.192.152.143:6771\r\nPort: 6881\r\nInfohash: "));
    CHECK(ends_with(m, "cookie: abc123\r\n\r\n\r\n"));
    auto p = Lsd::parse_message(m);
    REQUIRE(p);
    CHECK_EQ(p->port, u16(6881));
    REQUIRE(p->info_hashes.size() == 2);
    CHECK(p->info_hashes[1] == ih(2));
    CHECK_EQ(p->cookie, std::string("abc123"));

    std::string m6 = Lsd::build_message(Lsd::multicast_v6(), 51413, {ih(3)}, "");
    CHECK(m6.find("Host: [ff15::efc0:988f]:6771\r\n") != std::string::npos);
    CHECK(m6.find("cookie") == std::string::npos);

    // Case-insensitive headers, uppercase hex, LF-only line endings.
    std::string loose = "BT-SEARCH * HTTP/1.1\nhost: 239.192.152.143:6771\nPORT: 7000\nINFOHASH: " + ih(4).hex() +
                        "\n\n";
    for (auto& c : loose)
        if (c >= 'a' && c <= 'f') c = static_cast<char>(c - 'a' + 'A');
    auto q = Lsd::parse_message(loose);
    REQUIRE(q);
    CHECK_EQ(q->port, u16(7000));
    CHECK(q->info_hashes[0] == ih(4));
}

TEST(lsd_parse_rejects_malformed) {
    std::string hash = ih(1).hex();
    for (std::string bad : {std::string(""), std::string("GET / HTTP/1.1\r\nPort: 1\r\nInfohash: ") + hash + "\r\n\r\n",
                            std::string("BT-SEARCH * HTTP/1.1\r\nInfohash: ") + hash + "\r\n\r\n",
                            std::string("BT-SEARCH * HTTP/1.1\r\nPort: 0\r\nInfohash: ") + hash + "\r\n\r\n",
                            std::string("BT-SEARCH * HTTP/1.1\r\nPort: 70000\r\nInfohash: ") + hash + "\r\n\r\n",
                            std::string("BT-SEARCH * HTTP/1.1\r\nPort: x\r\nInfohash: ") + hash + "\r\n\r\n",
                            std::string("BT-SEARCH * HTTP/1.1\r\nPort: 6881\r\nInfohash: 1234\r\n\r\n"),
                            std::string("BT-SEARCH * HTTP/1.1\r\nPort: 6881\r\n\r\nInfohash: ") + hash + "\r\n",
                            std::string(9000, 'B')}) {
        CHECK(!Lsd::parse_message(bad));
    }
}

TEST(lsd_round_trip_between_two_clients) {
    // Two clients on one LAN: every datagram reaches both (multicast loopback on).
    std::vector<Datagram> wire_a, wire_b;
    std::vector<std::pair<Hash20, Endpoint>> found_a, found_b;
    Lsd a([&](const Endpoint& to, ByteSpan d) { wire_a.push_back({to, to_string(d)}); },
          [&](const Hash20& h, const Endpoint& p) { found_a.emplace_back(h, p); }, 6881);
    Lsd b([&](const Endpoint& to, ByteSpan d) { wire_b.push_back({to, to_string(d)}); },
          [&](const Hash20& h, const Endpoint& p) { found_b.emplace_back(h, p); }, 7000);
    CHECK(a.cookie() != b.cookie());
    TimePoint now = TimePoint{} + std::chrono::hours(1);
    a.add_torrent(ih(1), now);
    a.add_torrent(ih(2), now);
    b.add_torrent(ih(1), now);
    a.tick(now);
    REQUIRE(wire_a.size() == 2);  // IPv4 and IPv6 groups, both hashes in one datagram each
    CHECK(wire_a[0].to == Lsd::multicast_v4());
    CHECK(wire_a[1].to == Lsd::multicast_v6());
    Endpoint a_addr(IpAddress::v4(192, 168, 1, 20), 6771);
    Endpoint b_addr(IpAddress::v4(192, 168, 1, 30), 6771);
    for (const auto& d : wire_a) {
        CHECK(a.on_packet(a_addr, as_bytes(d.data), now));  // our own: ignored
        CHECK(b.on_packet(a_addr, as_bytes(d.data), now));
    }
    CHECK(found_a.empty());
    // b only has ih(1); the IPv6 copy is a duplicate and de-duplicated.
    REQUIRE(found_b.size() == 1);
    CHECK(found_b[0].first == ih(1));
    CHECK_EQ(found_b[0].second.to_string(), std::string("192.168.1.20:6881"));

    b.tick(now);
    REQUIRE(wire_b.size() == 2);
    CHECK(a.on_packet(Endpoint(*IpAddress::parse("fe80::1"), 6771), as_bytes(wire_b[1].data), now));
    REQUIRE(found_a.size() == 1);
    CHECK_EQ(found_a[0].second.to_string(), std::string("[fe80::1]:7000"));

    // Garbage is not LSD.
    CHECK(!a.on_packet(b_addr, as_bytes(std::string("d1:ad2:id20:xxxxxxxxxxxxxxxxxxxxe1:q4:pinge")), now));

    // Once the de-duplication window passes, the same peer is reported again.
    b.on_packet(a_addr, as_bytes(wire_a[0].data), now + Seconds(10));
    CHECK_EQ(found_b.size(), size_t(1));
    b.tick(now + Seconds(61));
    b.on_packet(a_addr, as_bytes(wire_a[0].data), now + Seconds(61));
    CHECK_EQ(found_b.size(), size_t(2));
}

TEST(lsd_rate_limits) {
    std::vector<Datagram> wire;
    LsdConfig cfg;
    cfg.ipv6 = false;
    Lsd lsd([&](const Endpoint& to, ByteSpan d) { wire.push_back({to, to_string(d)}); },
            [](const Hash20&, const Endpoint&) {}, 6881, cfg);
    TimePoint now = TimePoint{} + std::chrono::hours(1);
    lsd.add_torrent(ih(1), now);
    lsd.tick(now);
    CHECK_EQ(wire.size(), size_t(1));
    // Per torrent: not again for 5 minutes, and announce_now waits for min_gap.
    lsd.tick(now + Seconds(30));
    lsd.announce_now(ih(1), now + Seconds(30));
    lsd.tick(now + Seconds(30));
    CHECK_EQ(wire.size(), size_t(1));
    lsd.tick(now + Seconds(60));
    CHECK_EQ(wire.size(), size_t(2));
    lsd.tick(now + Seconds(359));
    CHECK_EQ(wire.size(), size_t(2));
    lsd.tick(now + Seconds(360));
    CHECK_EQ(wire.size(), size_t(3));

    // Global cap: 200 torrents, 16 per datagram, 12 datagrams per minute.
    std::vector<Datagram> wire2;
    Lsd many([&](const Endpoint& to, ByteSpan d) { wire2.push_back({to, to_string(d)}); },
             [](const Hash20&, const Endpoint&) {}, 6881, cfg);
    for (int i = 0; i < 200; ++i) {
        Hash20 h;
        h.bytes[0] = static_cast<u8>(i);
        h.bytes[1] = static_cast<u8>(i >> 8);
        many.add_torrent(h, now);
    }
    many.tick(now);
    CHECK_EQ(wire2.size(), size_t(12));
    for (const auto& d : wire2) CHECK(d.data.size() < 1400);
    auto parsed = Lsd::parse_message(wire2[0].data);
    REQUIRE(parsed);
    CHECK_EQ(parsed->info_hashes.size(), size_t(16));
    many.tick(now + Seconds(30));
    CHECK_EQ(wire2.size(), size_t(12));
    REQUIRE(many.next_wakeup());
    CHECK(*many.next_wakeup() == now + Seconds(60));
    many.tick(now + Seconds(60));
    CHECK_EQ(wire2.size(), size_t(13));  // the remaining 8 torrents

    // No listen port: nothing is sent.
    std::vector<Datagram> wire3;
    Lsd idle([&](const Endpoint& to, ByteSpan d) { wire3.push_back({to, to_string(d)}); },
             [](const Hash20&, const Endpoint&) {}, 0, cfg);
    idle.add_torrent(ih(9), now);
    idle.tick(now);
    CHECK(wire3.empty());
}
