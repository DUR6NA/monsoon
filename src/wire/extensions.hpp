// Extension protocol (BEP 10) payloads: extended handshake, ut_metadata (BEP 9),
// ut_pex (BEP 11), ut_holepunch (BEP 55), lt_donthave, upload_only (BEP 21);
// plus peer-id helpers (client name decoding for the UI, our own peer id).
//
// Parsers take the extended payload *after* the extension id byte (Message::payload
// of an `extended` message). Encoders append a complete wire message whose id is
// the one the remote peer assigned in its handshake "m" dictionary.
//
// Error convention: Errc::protocol_error = malformed (disconnect-worthy);
// Errc::unsupported = well-formed but unknown kind (ignore the message).
#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "base/bencode.hpp"
#include "base/endpoint.hpp"
#include "base/error.hpp"
#include "base/hash.hpp"
#include "base/types.hpp"

namespace mn::wire {

// Extension names and the ids Monsoon assigns for messages it *receives*
// (advertised in our handshake "m" dict). Same numbers as libtorrent.
namespace ext {
inline constexpr u8 handshake = 0;
inline constexpr u8 ut_pex = 1;
inline constexpr u8 ut_metadata = 2;
inline constexpr u8 upload_only = 3;
inline constexpr u8 ut_holepunch = 4;
inline constexpr u8 lt_donthave = 7;
inline constexpr std::string_view ut_pex_name = "ut_pex";
inline constexpr std::string_view ut_metadata_name = "ut_metadata";
inline constexpr std::string_view upload_only_name = "upload_only";
inline constexpr std::string_view ut_holepunch_name = "ut_holepunch";
inline constexpr std::string_view lt_donthave_name = "lt_donthave";
}  // namespace ext

// ---- BEP 10 extended handshake -------------------------------------------
struct ExtendedHandshake {
    // Extension name -> message id the sender wants to *receive* it on. Id 0 means
    // "disabled" (used in handshake updates to switch an extension off).
    std::vector<std::pair<std::string, u8>> m;
    std::optional<u16> listen_port;          // "p"
    std::string client;                      // "v" (sanitised UTF-8, at most 128 bytes)
    std::optional<IpAddress> your_ip;        // "yourip": how the sender sees our address
    std::optional<IpAddress> ipv4;           // "ipv4": sender's own IPv4 address
    std::optional<IpAddress> ipv6;           // "ipv6": sender's own IPv6 address
    std::optional<u32> reqq;                 // request queue depth the sender accepts (1..65535)
    std::optional<u64> metadata_size;        // BEP 9: size of the info dictionary (1..2^31)
    bool upload_only = false;                // BEP 21: sender is a seed or partial seed
    std::optional<i64> complete_ago;         // seconds since the sender last had every piece
    std::optional<bool> prefers_encryption;  // "e"
    // Parse only: the whole decoded dictionary, for keys not modelled above.
    BValue dict;

    u8 id_of(std::string_view name) const;   // 0 if absent or disabled
    void set_id(std::string_view name, u8 id);
};

void encode_extended_handshake(Bytes& out, const ExtendedHandshake& hs);  // full wire message (ext id 0)
std::string extended_handshake_payload(const ExtendedHandshake& hs);       // bencoded dict only
Error parse_extended_handshake(ByteSpan payload, ExtendedHandshake& out);

// ---- BEP 9 ut_metadata -----------------------------------------------------
inline constexpr u32 metadata_piece_size = 16 * 1024;
enum class MetadataMsgType : u8 { request = 0, data = 1, reject = 2 };

struct MetadataMessage {
    MetadataMsgType type = MetadataMsgType::request;
    u32 piece = 0;
    u64 total_size = 0;  // data only
    ByteSpan data;       // data only: the raw piece (points into the parsed payload)
};

// Number of 16 KiB metadata pieces for an info dictionary of `total_size` bytes.
inline u32 metadata_num_pieces(u64 total_size) {
    return static_cast<u32>((total_size + metadata_piece_size - 1) / metadata_piece_size);
}
Error parse_metadata_message(ByteSpan payload, MetadataMessage& out);
void encode_metadata_request(Bytes& out, u8 peer_ext_id, u32 piece);
void encode_metadata_data(Bytes& out, u8 peer_ext_id, u32 piece, u64 total_size, ByteSpan data);
void encode_metadata_reject(Bytes& out, u8 peer_ext_id, u32 piece);

// ---- BEP 11 ut_pex --------------------------------------------------------
namespace pex_flags {
inline constexpr u8 prefers_encryption = 0x01;
inline constexpr u8 seed = 0x02;  // upload only
inline constexpr u8 utp = 0x04;
inline constexpr u8 holepunch = 0x08;
inline constexpr u8 reachable = 0x10;  // outgoing connection: the address is connectable
}  // namespace pex_flags

struct PexPeer {
    Endpoint endpoint;
    u8 flags = 0;
    bool operator==(const PexPeer&) const = default;
};

struct PexMessage {
    std::vector<PexPeer> added;      // IPv4 and IPv6 mixed
    std::vector<Endpoint> dropped;
};

struct PexLimits {
    // Per address family and list. BEP 11 asks senders for at most 50, Transmission
    // sends 50, libtorrent up to 100; 200 leaves headroom for other clients while
    // still bounding the work a single message can cause.
    size_t max_added = 200;
    size_t max_dropped = 200;
};

// Entries with port 0, unspecified, multicast or broadcast addresses are skipped.
// More entries than the limits allow is a protocol error.
Error parse_pex(ByteSpan payload, PexMessage& out, const PexLimits& limits = {});
void encode_pex(Bytes& out, u8 peer_ext_id, const PexMessage& msg);

// ---- BEP 55 ut_holepunch ------------------------------------------------
enum class HolepunchType : u8 { rendezvous = 0, connect = 1, error = 2 };
enum class HolepunchError : u32 { none = 0, no_such_peer = 1, not_connected = 2, no_support = 3, no_self = 4 };
const char* holepunch_error_name(HolepunchError e);

struct HolepunchMessage {
    HolepunchType type = HolepunchType::rendezvous;
    Endpoint endpoint;
    HolepunchError error = HolepunchError::none;
};
Error parse_holepunch(ByteSpan payload, HolepunchMessage& out);
void encode_holepunch(Bytes& out, u8 peer_ext_id, const HolepunchMessage& msg);

// ---- lt_donthave / upload_only (libtorrent extensions) --------------------
// lt_donthave: the sender no longer has `piece` (4-byte big-endian index).
Error parse_donthave(ByteSpan payload, u32& piece);
void encode_donthave(Bytes& out, u8 peer_ext_id, u32 piece);
// upload_only message: one byte, non-zero = upload only.
Error parse_upload_only(ByteSpan payload, bool& upload_only);
void encode_upload_only(Bytes& out, u8 peer_ext_id, bool upload_only);

// ---- peer ids ---------------------------------------------------------------
inline constexpr std::string_view monsoon_peer_id_prefix = "-MN0100-";

// `prefix` (truncated to 20 bytes) followed by random [0-9A-Za-z] characters from
// the OS CSPRNG.
Hash20 generate_peer_id(std::string_view prefix = monsoon_peer_id_prefix);

// Human-readable client for the UI: "-qB4650-" -> "qBittorrent 4.6.5",
// "M7-4-0--" -> "Mainline 7.4.0", unknown ids -> "Unknown (...)".
std::string client_name(const Hash20& peer_id);
std::string client_name(ByteSpan peer_id);  // any length; < 20 bytes is zero-padded

}  // namespace mn::wire
