#ifdef _WIN32

#include "net/detail/platform.hpp"
// iphlpapi must come after winsock2
#include <iphlpapi.h>

#include <climits>

#include "base/encoding.hpp"
#include "base/strings.hpp"
#include "net/interfaces.hpp"

namespace mn::net {

namespace {

struct Adapter {
    NetworkInterface itf;
    u32 metric4 = UINT_MAX;
    u32 metric6 = UINT_MAX;
};

std::vector<Adapter> enumerate() {
    detail::ensure_net_init();
    const ULONG flags = GAA_FLAG_INCLUDE_GATEWAYS | GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST |
                        GAA_FLAG_SKIP_DNS_SERVER;
    ULONG size = 32 * 1024;
    std::vector<u8> buf;
    ULONG rc = ERROR_BUFFER_OVERFLOW;
    for (int tries = 0; tries < 5 && rc == ERROR_BUFFER_OVERFLOW; ++tries) {
        buf.resize(size);
        rc = ::GetAdaptersAddresses(AF_UNSPEC, flags, nullptr, reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data()),
                                    &size);
    }
    std::vector<Adapter> out;
    if (rc != NO_ERROR) return out;
    for (auto* a = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data()); a; a = a->Next) {
        Adapter ad;
        NetworkInterface& n = ad.itf;
        n.name = a->AdapterName ? a->AdapterName : "";
        n.friendly_name = a->FriendlyName ? wide_to_utf8(a->FriendlyName) : n.name;
        n.description = a->Description ? wide_to_utf8(a->Description) : "";
        n.index = a->IfIndex ? a->IfIndex : a->Ipv6IfIndex;
        n.up = a->OperStatus == IfOperStatusUp;
        n.loopback = a->IfType == IF_TYPE_SOFTWARE_LOOPBACK;
        n.point_to_point = a->IfType == IF_TYPE_PPP || a->IfType == IF_TYPE_TUNNEL;
        n.multicast = (a->Flags & IP_ADAPTER_NO_MULTICAST) == 0;
        n.mtu = a->Mtu == 0xFFFFFFFFu ? 0 : a->Mtu;
        n.link_speed_bps = a->TransmitLinkSpeed == ~ULONG64(0) ? 0 : a->TransmitLinkSpeed;
        for (auto* u = a->FirstUnicastAddress; u; u = u->Next) {
            auto ep = detail::from_sockaddr(u->Address.lpSockaddr, static_cast<size_t>(u->Address.iSockaddrLength));
            if (!ep) continue;
            InterfaceAddress ia;
            ia.addr = ep->addr;
            ia.prefix_length = u->OnLinkPrefixLength;
            ia.temporary = u->SuffixOrigin == IpSuffixOriginRandom;
            n.addresses.push_back(ia);
        }
        for (auto* g = a->FirstGatewayAddress; g; g = g->Next) {
            auto ep = detail::from_sockaddr(g->Address.lpSockaddr, static_cast<size_t>(g->Address.iSockaddrLength));
            if (ep && !ep->addr.is_unspecified()) n.gateways.push_back(ep->addr);
        }
        bool pseudo = icontains(n.description, "teredo") || icontains(n.description, "isatap") ||
                      icontains(n.description, "6to4") || icontains(n.description, "ip-https");
        n.vpn = !n.loopback && !pseudo &&
                (a->IfType == IF_TYPE_PPP || a->IfType == IF_TYPE_TUNNEL || a->IfType == IF_TYPE_PROP_VIRTUAL ||
                 looks_like_vpn(n.name, n.friendly_name, n.description));
        ad.metric4 = a->Ipv4Metric;
        ad.metric6 = a->Ipv6Metric;
        out.push_back(std::move(ad));
    }
    return out;
}

}  // namespace

std::vector<NetworkInterface> list_interfaces() {
    std::vector<NetworkInterface> out;
    for (auto& a : enumerate()) out.push_back(std::move(a.itf));
    return out;
}

std::optional<Gateway> default_gateway(IpAddress::Family family) {
    std::optional<Gateway> best;
    u32 best_metric = UINT_MAX;
    for (auto& a : enumerate()) {
        if (!a.itf.up || a.itf.loopback) continue;
        u32 metric = family == IpAddress::Family::v4 ? a.metric4 : a.metric6;
        for (const auto& g : a.itf.gateways) {
            if ((family == IpAddress::Family::v4) != g.is_v4()) continue;
            if (!best || metric < best_metric) {
                best = Gateway{g, a.itf.name, a.itf.index};
                best_metric = metric;
            }
        }
    }
    return best;
}

}  // namespace mn::net

#endif  // _WIN32
