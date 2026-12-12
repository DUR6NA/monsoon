// Packet codecs for NAT-PMP (RFC 6886) and PCP (RFC 6887) port mapping.
// Pure functions; the PortMapper state machine drives them.
#pragma once

#include <array>
#include <optional>
#include <string>

#include "base/endpoint.hpp"
#include "base/types.hpp"

namespace mn::tracker::natpmp {

inline constexpr u16 kServerPort = 5351;  // both protocols, on the default gateway

enum class Transport : u8 { tcp, udp };

// --- NAT-PMP ----------------------------------------------------------------------

enum NatPmpResult : u16 {
    natpmp_success = 0,
    natpmp_unsupported_version = 1,
    natpmp_not_authorized = 2,
    natpmp_network_failure = 3,
    natpmp_out_of_resources = 4,
    natpmp_unsupported_opcode = 5,
};

Bytes build_external_address_request();
// lifetime 0 with external port 0 deletes the mapping.
Bytes build_map_request(Transport t, u16 internal_port, u16 suggested_external_port, u32 lifetime);

struct NatPmpResponse {
    u8 opcode = 0;       // 128 + request opcode (128 address, 129 UDP, 130 TCP)
    u16 result = 0;
    u32 epoch = 0;       // seconds since the router's port mapping table was (re)initialised
    IpAddress external_ip;            // opcode 128
    u16 internal_port = 0;            // opcodes 129/130
    u16 external_port = 0;
    u32 lifetime = 0;
    bool is_address() const { return opcode == 128; }
    bool is_map() const { return opcode == 129 || opcode == 130; }
    Transport transport() const { return opcode == 130 ? Transport::tcp : Transport::udp; }
};
// Parses a version-0 response. nullopt for anything malformed, a request,
// or another version.
std::optional<NatPmpResponse> parse_natpmp_response(ByteSpan data);
std::string natpmp_result_text(u16 result);

// --- PCP ---------------------------------------------------------------------------

using Nonce = std::array<u8, 12>;

enum PcpResult : u8 {
    pcp_success = 0,
    pcp_unsupp_version = 1,
    pcp_not_authorized = 2,
    pcp_malformed_request = 3,
    pcp_unsupp_opcode = 4,
    pcp_unsupp_option = 5,
    pcp_malformed_option = 6,
    pcp_network_failure = 7,
    pcp_no_resources = 8,
    pcp_unsupp_protocol = 9,
    pcp_user_ex_quota = 10,
    pcp_cannot_provide_external = 11,
    pcp_address_mismatch = 12,
    pcp_excessive_remote_peers = 13,
};

inline constexpr u8 kPcpVersion = 2;
inline constexpr u8 kPcpOpMap = 1;

// MAP request (60 bytes). `client_ip` is our address as seen by the router
// (IPv4 is sent v4-mapped). `suggested_external_ip` unset means "any
// address of the client's family". Lifetime 0 deletes the mapping (same nonce).
Bytes build_pcp_map_request(Transport t, u16 internal_port, u16 suggested_external_port, u32 lifetime,
                            const IpAddress& client_ip, const Nonce& nonce,
                            const std::optional<IpAddress>& suggested_external_ip = std::nullopt);

struct PcpResponse {
    u8 version = 0;
    u8 opcode = 0;     // without the response bit
    u8 result = 0;
    u32 lifetime = 0;
    u32 epoch = 0;
    // MAP payload (only when opcode == MAP and the packet is long enough).
    bool has_map = false;
    Nonce nonce{};
    u8 protocol = 0;   // 6 TCP, 17 UDP
    u16 internal_port = 0;
    u16 external_port = 0;
    IpAddress external_ip;  // unmapped for IPv4
};
// Parses a PCP response (R bit set, version 2). nullopt otherwise.
std::optional<PcpResponse> parse_pcp_response(ByteSpan data);
std::string pcp_result_text(u8 result);

// A NAT-PMP-only router answers a PCP request with a version-0
// "unsupported version" response: fall back to NAT-PMP.
bool is_natpmp_version_rejection(ByteSpan data);

}  // namespace mn::tracker::natpmp
