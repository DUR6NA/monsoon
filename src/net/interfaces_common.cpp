#include <algorithm>

#include "base/strings.hpp"
#include "net/interfaces.hpp"

namespace mn::net {

bool looks_like_vpn(std::string_view name, std::string_view friendly, std::string_view desc) {
    // Pseudo-tunnels that are not VPNs.
    for (std::string_view s : {name, friendly, desc}) {
        if (icontains(s, "teredo") || icontains(s, "isatap") || icontains(s, "6to4") || icontains(s, "loopback"))
            return false;
    }
    // Linux-style interface name prefixes.
    static constexpr std::string_view kPrefixes[] = {"tun", "tap", "wg", "ppp", "ipsec", "vti", "utun",
                                                    "nordlynx", "proton", "mullvad", "tailscale", "zt", "gpd",
                                                    "cscotun", "vpn"};
    for (auto p : kPrefixes) {
        if (istarts_with(name, p) || istarts_with(friendly, p)) return true;
    }
    static constexpr std::string_view kWords[] = {
        "wireguard",  "wintun",        "tap-windows", "openvpn",    "vpn",       "nordlynx",   "tailscale",
        "zerotier",   "mullvad",       "proton",      "anyconnect", "fortinet",  "forticlient", "globalprotect",
        "pangp",      "juniper",       "pulse secure", "sonicwall", "checkpoint", "check point", "hamachi",
        "expressvpn", "surfshark",     "windscribe",  "cloudflare warp", "private internet access", "ipvanish",
        "softether",  "tunnel",        "point-to-point"};
    for (auto w : kWords) {
        if (icontains(friendly, w) || icontains(desc, w)) return true;
    }
    return false;
}

std::optional<u32> interface_index(std::string_view n) {
    if (n.empty()) return std::nullopt;
    for (const auto& i : list_interfaces())
        if (iequals(i.name, n) || iequals(i.friendly_name, n)) return i.index;
    return std::nullopt;
}

u64 network_fingerprint() {
    auto itfs = list_interfaces();
    std::sort(itfs.begin(), itfs.end(), [](const auto& a, const auto& b) { return a.name < b.name; });
    u64 h = 1469598103934665603ULL;  // FNV-1a
    auto mix = [&h](ByteSpan d) {
        for (u8 b : d) {
            h ^= b;
            h *= 1099511628211ULL;
        }
    };
    for (auto& i : itfs) {
        if (!i.up || i.loopback) continue;
        mix(as_bytes(i.name));
        u8 sep = 0xff;
        mix({&sep, 1});
        std::vector<IpAddress> addrs;
        for (const auto& a : i.addresses)
            if (!a.temporary) addrs.push_back(a.addr);
        std::sort(addrs.begin(), addrs.end());
        for (const auto& a : addrs) mix(a.span());
        mix({&sep, 1});
        std::sort(i.gateways.begin(), i.gateways.end());
        for (const auto& g : i.gateways) mix(g.span());
        mix({&sep, 1});
    }
    return h;
}

}  // namespace mn::net
