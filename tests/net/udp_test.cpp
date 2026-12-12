#include "net/interfaces.hpp"
#include "net/udp.hpp"
#include "net_test_util.hpp"

using namespace mn;
using namespace mn::net;
using namespace mn::net::testutil;

TEST(udp_send_receive_loopback) {
    EventLoop loop;
    UdpSocket a(loop), b(loop);
    REQUIRE(!a.bind(Endpoint(IpAddress::loopback_v4(), 0)));
    REQUIRE(!b.bind(Endpoint(IpAddress::loopback_v4(), 0)));
    CHECK(!a.set_buffer_sizes(4 << 20, 4 << 20));
    CHECK(!b.set_buffer_sizes(4 << 20, 4 << 20));
    auto [rb, sb] = b.buffer_sizes();
    CHECK(rb > 0 && sb > 0);
    std::fprintf(stderr, "    (udp buffers after 4 MB request: recv %d, send %d)\n", rb, sb);

    constexpr int kN = 400;
    std::vector<int> got;
    Endpoint from_seen;
    b.set_receive_handler([&](const Endpoint& from, ByteSpan d) {
        from_seen = from;
        if (d.size() == 1200) got.push_back(d[0] | (d[1] << 8));
    });
    Endpoint to = *b.local_endpoint();
    int sent = 0, drops = 0;
    for (int i = 0; i < kN; ++i) {
        Bytes p(1200, static_cast<u8>(i));
        p[0] = static_cast<u8>(i);
        p[1] = static_cast<u8>(i >> 8);
        Error e = a.send_to(to, p);
        if (!e) ++sent;
        else if (e == Errc::would_block) ++drops;
        else CHECK(false);
        if (i % 50 == 0) loop.run_for(1ms);  // let the receiver drain
    }
    REQUIRE(run_until(loop, [&] { return static_cast<int>(got.size()) >= sent; }, 5s));
    CHECK_EQ(static_cast<int>(got.size()), sent);
    CHECK(sent > kN * 9 / 10);
    const Endpoint a_ep = *a.local_endpoint();
    CHECK_EQ(from_seen, a_ep);
    // Loopback preserves order.
    bool ordered = true;
    for (size_t i = 1; i < got.size(); ++i) ordered = ordered && got[i] > got[i - 1];
    CHECK(ordered);
    auto s = loop.stats();
    CHECK_EQ(s.udp_datagrams_out, static_cast<u64>(sent));
    CHECK_EQ(s.udp_datagrams_in, static_cast<u64>(sent));
    CHECK_EQ(s.udp_send_drops, static_cast<u64>(drops));
    CHECK_EQ(s.udp_sockets_open, u64(2));
}

TEST(udp_large_datagram_and_empty_datagram) {
    EventLoop loop;
    UdpSocket a(loop), b(loop);
    REQUIRE(!a.bind(Endpoint(IpAddress::loopback_v4(), 0)));
    REQUIRE(!b.bind(Endpoint(IpAddress::loopback_v4(), 0)));
    std::vector<size_t> sizes;
    b.set_receive_handler([&](const Endpoint&, ByteSpan d) { sizes.push_back(d.size()); });
    Bytes big(60000, 0xAB);
    REQUIRE(!a.send_to(*b.local_endpoint(), big));
    REQUIRE(!a.send_to(*b.local_endpoint(), ByteSpan()));
    REQUIRE(run_until(loop, [&] { return sizes.size() == 2; }, 5s));
    CHECK_EQ(sizes[0], size_t(60000));
    CHECK_EQ(sizes[1], size_t(0));
    Bytes too_big(70000);
    CHECK(a.send_to(*b.local_endpoint(), too_big) == Errc::too_large);
}

TEST(udp_icmp_unreachable_does_not_break_receive) {
    EventLoop loop;
    UdpSocket a(loop), b(loop);
    REQUIRE(!a.bind(Endpoint(IpAddress::loopback_v4(), 0)));
    REQUIRE(!b.bind(Endpoint(IpAddress::loopback_v4(), 0)));
    int got = 0;
    a.set_receive_handler([&](const Endpoint&, ByteSpan) { ++got; });
    // Send to a closed port: Windows reports WSAECONNRESET on the next receive
    // unless SIO_UDP_CONNRESET is disabled.
    Endpoint dead;
    {
        UdpSocket tmp(loop);
        REQUIRE(!tmp.bind(Endpoint(IpAddress::loopback_v4(), 0)));
        dead = *tmp.local_endpoint();
    }
    static const std::string x = "x";
    for (int i = 0; i < 5; ++i) (void)a.send_to(dead, as_bytes(x));
    loop.run_for(50ms);
    REQUIRE(!b.send_to(*a.local_endpoint(), as_bytes(x)));
    REQUIRE(run_until(loop, [&] { return got == 1; }, 3s));
}

TEST(udp_handler_may_destroy_socket) {
    EventLoop loop;
    auto a = std::make_unique<UdpSocket>(loop);
    UdpSocket b(loop);
    REQUIRE(!a->bind(Endpoint(IpAddress::loopback_v4(), 0)));
    REQUIRE(!b.bind(Endpoint(IpAddress::loopback_v4(), 0)));
    int calls = 0;
    a->set_receive_handler([&](const Endpoint&, ByteSpan) {
        ++calls;
        a.reset();
    });
    static const std::string x = "hello";
    for (int i = 0; i < 20; ++i) (void)b.send_to(*a->local_endpoint(), as_bytes(x));
    REQUIRE(run_until(loop, [&] { return !a; }, 3s));
    loop.run_for(50ms);
    CHECK_EQ(calls, 1);
}

TEST(udp_family_mismatch_and_unbound) {
    EventLoop loop;
    UdpSocket a(loop);
    static const std::string x = "x";
    CHECK(a.send_to(Endpoint(IpAddress::loopback_v4(), 1), as_bytes(x)) == Errc::invalid_argument);
    REQUIRE(!a.bind(Endpoint(IpAddress::loopback_v4(), 0)));
    CHECK(a.send_to(Endpoint(IpAddress::loopback_v6(), 1), as_bytes(x)) == Errc::invalid_argument);
    CHECK(a.bind(Endpoint(IpAddress::loopback_v4(), 0)) == Errc::invalid_argument);  // already bound
    a.close();
    CHECK(!a.is_open());
    CHECK(a.send_to(Endpoint(IpAddress::loopback_v4(), 1), as_bytes(x)) == Errc::invalid_argument);
    CHECK_EQ(loop.stats().udp_sockets_open, u64(0));
}

TEST(udp_ipv6_loopback) {
    EventLoop loop;
    UdpSocket a(loop), b(loop);
    if (Error e = a.bind(Endpoint(IpAddress::loopback_v6(), 0))) {
        skip("udp_ipv6_loopback", e.message());
        return;
    }
    REQUIRE(!b.bind(Endpoint(IpAddress::loopback_v6(), 0)));
    std::string got;
    b.set_receive_handler([&](const Endpoint& from, ByteSpan d) {
        CHECK(from.is_v6());
        got = std::string(as_string_view(d));
    });
    static const std::string x = "six";
    REQUIRE(!a.send_to(*b.local_endpoint(), as_bytes(x)));
    REQUIRE(run_until(loop, [&] { return !got.empty(); }, 3s));
    CHECK_EQ(got, x);
}

TEST(udp_multicast_loopback) {
    EventLoop loop;
    const IpAddress group = IpAddress::v4(239, 192, 152, 143);  // the LSD group
    // Multicast loopback only reaches members on the interface the datagram
    // leaves through, so join and send on the same one (prefer the interface
    // carrying the default route).
    std::optional<IpAddress> iface;
    for (const auto& itf : list_interfaces()) {
        if (!itf.up || !itf.multicast || itf.loopback) continue;
        for (const auto& a : itf.addresses) {
            if (!a.addr.is_v4() || a.addr.is_link_local()) continue;
            if (!iface || !itf.gateways.empty()) iface = a.addr;
        }
    }
    if (!iface) {
        skip("udp_multicast_loopback", "no multicast-capable IPv4 interface");
        return;
    }
    UdpSocket rx(loop), tx(loop);
    UdpSocket::BindOptions bo;
    bo.reuse_address = true;
    REQUIRE(!rx.bind(Endpoint(IpAddress::any_v4(), 0), bo));
    u16 port = rx.local_endpoint()->port;
    if (Error e = rx.join_multicast(group, iface)) {
        skip("udp_multicast_loopback", "cannot join multicast group: " + e.message());
        return;
    }
    REQUIRE(!tx.bind(Endpoint(IpAddress::any_v4(), 0)));
    CHECK(!tx.set_multicast_ttl(1));
    CHECK(!tx.set_multicast_loopback(true));
    CHECK(!tx.set_multicast_interface(*iface));
    std::string got;
    rx.set_receive_handler([&](const Endpoint&, ByteSpan d) { got = std::string(as_string_view(d)); });
    static const std::string msg = "BT-SEARCH * HTTP/1.1\r\n\r\n";
    Error se;
    for (int i = 0; i < 5 && got.empty(); ++i) {
        se = tx.send_to(Endpoint(group, port), as_bytes(msg));
        run_until(loop, [&] { return !got.empty(); }, 200ms);
    }
    if (got.empty()) {
        skip("udp_multicast_loopback", "no multicast loopback on this host (send: " + se.message() + ")");
        return;
    }
    CHECK_EQ(got, msg);
    CHECK(!rx.leave_multicast(group, iface));
    CHECK(rx.join_multicast(IpAddress::v4(10, 0, 0, 1)) == Errc::invalid_argument);
}
