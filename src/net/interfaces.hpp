// Network interfaces, gateways and a cheap "did the network change" token.
// All functions are thread-safe and blocking (a few milliseconds); call them
// from a worker or at a low rate from the loop thread.
#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "base/endpoint.hpp"
#include "base/types.hpp"

namespace mn::net {

struct InterfaceAddress {
    IpAddress addr;
    u8 prefix_length = 0;
    bool temporary = false;  // IPv6 privacy address (rotates; Windows only)
};

struct NetworkInterface {
    std::string name;           // Windows: adapter name ("{GUID}"); Linux: "eth0"
    std::string friendly_name;  // Windows: "Wi-Fi"; Linux: same as name
    std::string description;    // Windows: driver description; Linux: empty
    u32 index = 0;              // OS interface index
    std::vector<InterfaceAddress> addresses;
    std::vector<IpAddress> gateways;
    bool up = false;
    bool loopback = false;
    bool point_to_point = false;
    bool multicast = false;
    u32 mtu = 0;
    u64 link_speed_bps = 0;  // 0 = unknown
    // Best-effort guess that this is a VPN / tunnel (WireGuard, OpenVPN,
    // TAP/TUN, wintun, PPP, IPsec, commercial VPN clients...).
    bool vpn = false;
};

std::vector<NetworkInterface> list_interfaces();

struct Gateway {
    IpAddress address;
    std::string interface_name;
    u32 interface_index = 0;
};
// Default route's gateway for a family (lowest metric), if any.
std::optional<Gateway> default_gateway(IpAddress::Family family);

// Hash over up, non-loopback interfaces, their (non-temporary) addresses and
// gateways. Changes when the network changes, e.g. a VPN drops.
u64 network_fingerprint();

// Index of the interface whose name or friendly name matches (case-insensitive).
std::optional<u32> interface_index(std::string_view name_or_friendly_name);

// Heuristic used for NetworkInterface::vpn (exposed for tests).
bool looks_like_vpn(std::string_view name, std::string_view friendly_name, std::string_view description);

}  // namespace mn::net
