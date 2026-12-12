#include "net/interfaces.hpp"
#include "net/resolver.hpp"
#include "net_test_util.hpp"

using namespace mn;
using namespace mn::net;
using namespace mn::net::testutil;

TEST(resolver_literals_and_localhost) {
    EventLoop loop;
    Resolver r(loop);
    int done = 0;
    bool in_call = true;
    bool reentrant = false;
    std::vector<Endpoint> lit, lit6, local;
    r.resolve("1.2.3.4", 80, [&](Error e, std::vector<Endpoint> eps) {
        reentrant = reentrant || in_call;
        CHECK(!e);
        lit = std::move(eps);
        ++done;
    });
    r.resolve("[2001:db8::1]", 443, [&](Error e, std::vector<Endpoint> eps) {
        CHECK(!e);
        lit6 = std::move(eps);
        ++done;
    });
    r.resolve("localhost", 6881, [&](Error e, std::vector<Endpoint> eps) {
        CHECK(!e);
        local = std::move(eps);
        ++done;
    });
    in_call = false;
    CHECK_EQ(done, 0);  // never invoked from inside resolve()
    REQUIRE(run_until(loop, [&] { return done == 3; }, 5s));
    CHECK(!reentrant);
    REQUIRE(lit.size() == 1);
    CHECK_EQ(lit[0].to_string(), std::string("1.2.3.4:80"));
    REQUIRE(lit6.size() == 1);
    CHECK_EQ(lit6[0].to_string(), std::string("[2001:db8::1]:443"));
    REQUIRE(!local.empty());
    CHECK(local[0].addr == IpAddress::loopback_v4());
    CHECK_EQ(local[0].port, u16(6881));
}

TEST(resolver_family_preferences) {
    EventLoop loop;
    Resolver r(loop);
    int done = 0;
    Error v4only_on_v6;
    std::vector<Endpoint> pv6;
    r.resolve("::1", 1, [&](Error e, std::vector<Endpoint>) {
        v4only_on_v6 = e;
        ++done;
    }, FamilyPreference::v4_only);
    r.resolve("localhost", 2, [&](Error e, std::vector<Endpoint> eps) {
        CHECK(!e);
        pv6 = eps;
        ++done;
    }, FamilyPreference::prefer_v6);
    REQUIRE(run_until(loop, [&] { return done == 2; }, 5s));
    CHECK(v4only_on_v6 == Errc::dns_failure);
    REQUIRE(pv6.size() == 2);
    CHECK(pv6[0].is_v6());
}

TEST(resolver_cancel_and_bad_names) {
    EventLoop loop;
    Resolver r(loop);
    bool cancelled_called = false;
    u64 id = r.resolve("localhost", 1, [&](Error, std::vector<Endpoint>) { cancelled_called = true; });
    r.cancel(id);
    bool bad_done = false;
    Error bad;
    r.resolve("bad host!", 1, [&](Error e, std::vector<Endpoint>) {
        bad = e;
        bad_done = true;
    });
    REQUIRE(run_until(loop, [&] { return bad_done; }, 5s));
    loop.run_for(20ms);
    CHECK(!cancelled_called);
    CHECK(bad);
}

TEST(resolver_real_name_and_cache) {
    EventLoop loop;
    Resolver r(loop);
    bool done = false;
    Error err;
    std::vector<Endpoint> eps;
    r.resolve("example.com", 80, [&](Error e, std::vector<Endpoint> v) {
        err = e;
        eps = std::move(v);
        done = true;
    });
    REQUIRE(run_until(loop, [&] { return done; }, 20s));
    if (err) {
        skip("resolver_real_name_and_cache", "no DNS: " + err.message());
        return;
    }
    CHECK(!eps.empty());
    auto before = loop.stats();
    CHECK(before.dns_lookups + before.dns_cache_hits >= 1);  // the cache is process-wide
    done = false;
    r.resolve("EXAMPLE.com", 81, [&](Error e, std::vector<Endpoint> v) {
        CHECK(!e);
        CHECK(!v.empty() && v[0].port == 81);
        done = true;
    });
    REQUIRE(run_until(loop, [&] { return done; }, 5s));
    CHECK_EQ(loop.stats().dns_cache_hits, before.dns_cache_hits + 1);
}

TEST(resolver_destroyed_with_pending_lookup) {
    EventLoop loop;
    bool called = false;
    {
        Resolver r(loop);
        r.resolve("example.org", 80, [&](Error, std::vector<Endpoint>) { called = true; });
    }
    loop.run_for(100ms);
    CHECK(!called);
}

TEST(interfaces_list_has_loopback) {
    auto itfs = list_interfaces();
    REQUIRE(!itfs.empty());
    bool loop_found = false;
    for (const auto& i : itfs) {
        std::string addrs;
        for (const auto& a : i.addresses) addrs += " " + a.addr.to_string() + "/" + std::to_string(a.prefix_length);
        std::string gws;
        for (const auto& g : i.gateways) gws += " " + g.to_string();
        std::fprintf(stderr, "    if %-3u %-28s up=%d lo=%d vpn=%d mtu=%u%s%s%s\n", i.index,
                     i.friendly_name.substr(0, 28).c_str(), i.up, i.loopback, i.vpn, i.mtu, addrs.c_str(),
                     gws.empty() ? "" : " gw:", gws.c_str());
        if (i.loopback)
            for (const auto& a : i.addresses)
                if (a.addr.is_loopback()) loop_found = true;
    }
    CHECK(loop_found);
    auto f1 = network_fingerprint();
    auto f2 = network_fingerprint();
    CHECK_EQ(f1, f2);
    if (auto gw = default_gateway(IpAddress::Family::v4))
        std::fprintf(stderr, "    default IPv4 gateway %s via %s\n", gw->address.to_string().c_str(),
                     gw->interface_name.c_str());
    // Name lookup of an existing interface.
    CHECK(interface_index(itfs[0].name).has_value());
    CHECK(!interface_index("definitely-not-an-interface-xyz").has_value());
}

TEST(interfaces_vpn_heuristic) {
    CHECK(looks_like_vpn("wg0", "wg0", ""));
    CHECK(looks_like_vpn("tun0", "tun0", ""));
    CHECK(looks_like_vpn("{GUID}", "Mullvad", "Mullvad Tunnel"));
    CHECK(looks_like_vpn("{GUID}", "Ethernet 3", "TAP-Windows Adapter V9"));
    CHECK(looks_like_vpn("{GUID}", "ProtonVPN", "WireGuard Tunnel"));
    CHECK(!looks_like_vpn("eth0", "eth0", ""));
    CHECK(!looks_like_vpn("{GUID}", "Wi-Fi", "Intel(R) Wi-Fi 6 AX201 160MHz"));
    CHECK(!looks_like_vpn("{GUID}", "Teredo Tunneling Pseudo-Interface", "Teredo Tunneling Pseudo-Interface"));
}
