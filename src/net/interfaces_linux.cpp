#ifdef __linux__

#include <ifaddrs.h>
#include <net/if.h>

#include <climits>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <map>
#include <sstream>

#include "base/strings.hpp"
#include "net/detail/platform.hpp"
#include "net/interfaces.hpp"

namespace mn::net {

namespace {

struct Route {
    std::string iface;
    IpAddress gateway;
    u32 metric = UINT_MAX;
};

std::string read_small_file(const std::string& path) {
    std::ifstream f(path);
    if (!f) return {};
    std::string s;
    std::getline(f, s);
    return std::string(trim(s));
}

u8 prefix_from_mask(const sockaddr* sa) {
    if (!sa) return 0;
    const u8* b = nullptr;
    size_t n = 0;
    if (sa->sa_family == AF_INET) {
        b = reinterpret_cast<const u8*>(&reinterpret_cast<const sockaddr_in*>(sa)->sin_addr);
        n = 4;
    } else if (sa->sa_family == AF_INET6) {
        b = reinterpret_cast<const u8*>(&reinterpret_cast<const sockaddr_in6*>(sa)->sin6_addr);
        n = 16;
    } else {
        return 0;
    }
    int bits = 0;
    for (size_t i = 0; i < n; ++i) {
        u8 v = b[i];
        while (v & 0x80) {
            ++bits;
            v = static_cast<u8>(v << 1);
        }
        if (b[i] != 0xFF) break;
    }
    return static_cast<u8>(bits);
}

int hexval(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

// IPv4 default routes from /proc/net/route (addresses are the raw __be32
// printed as a host-order hex number).
std::vector<Route> default_routes_v4() {
    std::vector<Route> out;
    std::ifstream f("/proc/net/route");
    std::string line;
    std::getline(f, line);  // header
    while (std::getline(f, line)) {
        std::istringstream ss(line);
        std::string iface, dest, gw, flags_s, refcnt, use, metric_s, mask;
        if (!(ss >> iface >> dest >> gw >> flags_s >> refcnt >> use >> metric_s >> mask)) continue;
        unsigned long d = std::strtoul(dest.c_str(), nullptr, 16);
        unsigned long m = std::strtoul(mask.c_str(), nullptr, 16);
        unsigned long g = std::strtoul(gw.c_str(), nullptr, 16);
        unsigned long flags = std::strtoul(flags_s.c_str(), nullptr, 16);
        if (d != 0 || m != 0 || g == 0 || !(flags & 0x2 /*RTF_GATEWAY*/) || !(flags & 0x1 /*RTF_UP*/)) continue;
        u32 g32 = static_cast<u32>(g);
        u8 b[4];
        std::memcpy(b, &g32, 4);  // host-order dump of a network-order value
        Route r;
        r.iface = iface;
        r.gateway = IpAddress::v4(b[0], b[1], b[2], b[3]);
        r.metric = static_cast<u32>(std::strtoul(metric_s.c_str(), nullptr, 10));
        out.push_back(r);
    }
    return out;
}

// IPv6 default routes from /proc/net/ipv6_route.
std::vector<Route> default_routes_v6() {
    std::vector<Route> out;
    std::ifstream f("/proc/net/ipv6_route");
    std::string line;
    while (std::getline(f, line)) {
        std::istringstream ss(line);
        std::string dest, dlen, src, slen, nh, metric_s, refcnt, use, flags_s, iface;
        if (!(ss >> dest >> dlen >> src >> slen >> nh >> metric_s >> refcnt >> use >> flags_s >> iface)) continue;
        if (dest.size() != 32 || nh.size() != 32) continue;
        if (dest != std::string(32, '0') || dlen != "00") continue;
        if (iface == "lo") continue;
        std::array<u8, 16> b{};
        bool ok = true;
        for (size_t i = 0; i < 16; ++i) {
            int hi = hexval(nh[2 * i]), lo = hexval(nh[2 * i + 1]);
            if (hi < 0 || lo < 0) {
                ok = false;
                break;
            }
            b[i] = static_cast<u8>(hi << 4 | lo);
        }
        if (!ok) continue;
        IpAddress g = IpAddress::v6(b);
        if (g.is_unspecified()) continue;
        Route r;
        r.iface = iface;
        r.gateway = g;
        r.metric = static_cast<u32>(std::strtoul(metric_s.c_str(), nullptr, 16));
        out.push_back(r);
    }
    return out;
}

}  // namespace

std::vector<NetworkInterface> list_interfaces() {
    std::vector<NetworkInterface> out;
    ifaddrs* list = nullptr;
    if (::getifaddrs(&list) != 0) return out;
    std::map<std::string, size_t> by_name;
    for (ifaddrs* p = list; p; p = p->ifa_next) {
        if (!p->ifa_name) continue;
        std::string name = p->ifa_name;
        // Alias labels ("eth0:1") belong to the base interface.
        if (auto colon = name.find(':'); colon != std::string::npos) name.resize(colon);
        auto it = by_name.find(name);
        if (it == by_name.end()) {
            NetworkInterface n;
            n.name = name;
            n.friendly_name = name;
            n.index = ::if_nametoindex(name.c_str());
            it = by_name.emplace(name, out.size()).first;
            out.push_back(std::move(n));
        }
        NetworkInterface& n = out[it->second];
        unsigned flags = p->ifa_flags;
        n.up = n.up || ((flags & IFF_UP) && (flags & IFF_RUNNING));
        n.loopback = n.loopback || (flags & IFF_LOOPBACK);
        n.point_to_point = n.point_to_point || (flags & IFF_POINTOPOINT);
        n.multicast = n.multicast || (flags & IFF_MULTICAST);
        if (p->ifa_addr && (p->ifa_addr->sa_family == AF_INET || p->ifa_addr->sa_family == AF_INET6)) {
            size_t len = p->ifa_addr->sa_family == AF_INET ? sizeof(sockaddr_in) : sizeof(sockaddr_in6);
            if (auto ep = detail::from_sockaddr(p->ifa_addr, len)) {
                InterfaceAddress ia;
                ia.addr = ep->addr;
                ia.prefix_length = prefix_from_mask(p->ifa_netmask);
                bool dup = false;
                for (const auto& x : n.addresses) dup = dup || x.addr == ia.addr;
                if (!dup) n.addresses.push_back(ia);
            }
        }
    }
    ::freeifaddrs(list);

    auto v4 = default_routes_v4();
    auto v6 = default_routes_v6();
    for (auto& n : out) {
        std::string base = "/sys/class/net/" + n.name + "/";
        if (auto v = parse_uint(read_small_file(base + "mtu")); v && *v < (1u << 30)) n.mtu = static_cast<u32>(*v);
        if (auto v = parse_int(read_small_file(base + "speed")); v && *v > 0) n.link_speed_bps = static_cast<u64>(*v) * 1000000ULL;
        auto type = parse_uint(read_small_file(base + "type"));
        // ARPHRD_NONE (65534): tun / WireGuard; ARPHRD_PPP (512).
        bool tunnel_type = type && (*type == 65534 || *type == 512);
        n.vpn = !n.loopback && (tunnel_type || looks_like_vpn(n.name, n.friendly_name, n.description));
        for (const auto& r : v4)
            if (r.iface == n.name) n.gateways.push_back(r.gateway);
        for (const auto& r : v6)
            if (r.iface == n.name) n.gateways.push_back(r.gateway);
    }
    return out;
}

std::optional<Gateway> default_gateway(IpAddress::Family family) {
    auto routes = family == IpAddress::Family::v4 ? default_routes_v4() : default_routes_v6();
    const Route* best = nullptr;
    for (const auto& r : routes)
        if (!best || r.metric < best->metric) best = &r;
    if (!best) return std::nullopt;
    return Gateway{best->gateway, best->iface, ::if_nametoindex(best->iface.c_str())};
}

}  // namespace mn::net

#endif  // __linux__
