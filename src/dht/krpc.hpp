// KRPC messages (BEP 5) with the IPv6 (BEP 32), security (BEP 42), scrape
// (BEP 33) and read-only (BEP 43) extensions: a flat message model plus a
// hostile-input-safe parser and a canonical encoder.
#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "base/endpoint.hpp"
#include "dht/bloom.hpp"
#include "dht/node_id.hpp"

namespace mn::dht {

enum class Method : u8 { ping, find_node, get_peers, announce_peer, unknown };
const char* method_name(Method m);  // "unknown" for Method::unknown
Method method_from_name(std::string_view name);

enum class MessageType : u8 { query, response, error };

// KRPC error codes (BEP 5).
namespace errcode {
inline constexpr int generic = 201;
inline constexpr int server = 202;
inline constexpr int protocol = 203;  // malformed packet, invalid arguments, bad token
inline constexpr int method_unknown = 204;
}  // namespace errcode

struct NodeInfo {
    NodeId id{};
    Endpoint ep;
    bool operator==(const NodeInfo&) const = default;
};

// Hard limits applied while parsing remote input.
inline constexpr size_t kMaxPacketSize = 4096;
inline constexpr size_t kMaxTransactionIdSize = 32;
inline constexpr size_t kMaxTokenSize = 64;
inline constexpr size_t kMaxNodesPerKey = 32;   // per "nodes"/"nodes6" string
inline constexpr size_t kMaxValues = 1000;      // per "values" list

struct Message {
    MessageType type = MessageType::query;
    std::string tid;      // "t", opaque
    std::string version;  // "v", optional client version (truncated to 16 bytes)
    bool read_only = false;           // "ro": 1 (BEP 43, queries)
    std::optional<Endpoint> ip;       // "ip": requester as seen by the responder (BEP 42)

    // Query
    Method method = Method::unknown;
    std::string method_name;  // raw "q" (<= 32 bytes); encoder uses it for Method::unknown

    // Query args / response values
    bool has_id = false;
    NodeId id{};
    bool has_target = false;
    NodeId target{};              // find_node "target"; get_peers/announce_peer "info_hash"
    bool want_v4 = false;         // "want": ["n4"] (BEP 32)
    bool want_v6 = false;         // "want": ["n6"]
    std::string token;
    bool has_port = false;
    u16 port = 0;
    bool implied_port = false;
    bool seed = false;            // announce_peer "seed" (BEP 33)
    bool scrape = false;          // get_peers "scrape" (BEP 33)
    bool noseed = false;          // get_peers "noseed" (BEP 33)

    // Response
    bool nodes_present = false;   // encode "nodes" even when empty
    std::vector<NodeInfo> nodes;  // IPv4 compact node info (26 bytes each)
    bool nodes6_present = false;
    std::vector<NodeInfo> nodes6;  // IPv6 compact node info (38 bytes each)
    bool values_present = false;
    std::vector<Endpoint> values;  // peers, IPv4 and/or IPv6
    std::optional<ScrapeBloom> bf_seeds;  // "BFsd"
    std::optional<ScrapeBloom> bf_peers;  // "BFpe"

    // Error
    int error_code = 0;
    std::string error_message;
};

// Parses one datagram. Returns false (with a reason in *why) if it is not a
// well-formed KRPC message. Unknown keys are ignored; oversized lists are
// truncated to the limits above; malformed optional fields are dropped.
bool parse_message(ByteSpan data, Message& out, std::string* why = nullptr);

// Bencodes a message (keys sorted, only present fields emitted).
std::string encode_message(const Message& m);

void append_compact_node(std::string& out, const NodeInfo& n);
// Parses concatenated compact node infos (26 bytes for IPv4, 38 for IPv6),
// at most `max` entries; a trailing partial entry is ignored.
std::vector<NodeInfo> parse_compact_nodes(ByteSpan data, IpAddress::Family family, size_t max);

}  // namespace mn::dht
