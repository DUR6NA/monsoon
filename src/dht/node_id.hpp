// DHT node ids: XOR distance, id generation and the BEP 42 binding between a
// node id and the node's external IP address.
#pragma once

#include "base/endpoint.hpp"
#include "base/hash.hpp"

namespace mn::dht {

using NodeId = Hash20;

// <0 if `a` is closer to `target` than `b`, 0 if equally close (a == b), >0 otherwise.
int compare_distance(const NodeId& a, const NodeId& b, const NodeId& target);
inline bool closer(const NodeId& a, const NodeId& b, const NodeId& target) {
    return compare_distance(a, b, target) < 0;
}
// Number of leading bits `a` and `b` share (0..160).
int common_prefix_bits(const NodeId& a, const NodeId& b);
// XOR distance between `a` and `b` as a fraction of the id space, in [0, 1).
double normalized_distance(const NodeId& a, const NodeId& b);

NodeId random_node_id();  // from the OS CSPRNG
// Random id whose first `prefix_bits` bits equal `base`'s. With
// `flip_next_bit` the following bit differs from `base`, so the result shares
// exactly `prefix_bits` bits with it (a target inside a given routing bucket).
NodeId random_id_with_prefix(const NodeId& base, int prefix_bits, bool flip_next_bit);

// ---- BEP 42 ---------------------------------------------------------------
// The first 21 bits of a node id are derived from crc32c of the (masked)
// external IP and a 3-bit random number r, which is stored in the last byte.

// Deterministic form used by the BEP's test vectors: `rand_byte` becomes byte 19
// (its low 3 bits are r) and `fill` supplies every other random bit.
NodeId bep42_node_id(const IpAddress& ip, u8 rand_byte, const NodeId& fill);
NodeId bep42_node_id(const IpAddress& ip);  // random r and fill
// True if `id`'s first 21 bits match `ip` (strict; no exemptions).
bool bep42_id_matches(const NodeId& id, const IpAddress& ip);
// Local/private addresses are exempt from the BEP 42 restriction.
bool bep42_exempt(const IpAddress& ip);
inline bool bep42_verify(const NodeId& id, const IpAddress& ip) {
    return bep42_exempt(ip) || bep42_id_matches(id, ip);
}

// ---- address helpers --------------------------------------------------------
// Network-prefix key used to limit how many nodes of one network we accept:
// the /24 for IPv4, the /64 for IPv6.
u64 ip_prefix_key(const IpAddress& ip);
// Plausible remote node/peer address of family `f` (port != 0, unicast, ...).
bool usable_endpoint(const Endpoint& ep, IpAddress::Family f);

}  // namespace mn::dht
