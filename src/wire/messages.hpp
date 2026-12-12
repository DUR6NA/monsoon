// BitTorrent peer wire protocol: handshake and message encoders (BEP 3, 6, 10, 52).
//
// Every encoder appends one complete, length-prefixed message to `out`. Parsing
// lives in parser.hpp. All integers on the wire are big-endian.
#pragma once

#include <array>
#include <string_view>
#include <vector>

#include "base/bitfield.hpp"
#include "base/endpoint.hpp"
#include "base/hash.hpp"
#include "base/types.hpp"

namespace mn::wire {

inline constexpr std::string_view protocol_name = "BitTorrent protocol";
inline constexpr size_t handshake_size = 68;   // 1 + 19 + 8 + 20 + 20
inline constexpr size_t handshake_info_hash_end = 48;  // bytes up to and including the info hash
inline constexpr u32 block_size = 16 * 1024;   // standard request size

// Wire message ids.
enum class MsgId : u8 {
    choke = 0,
    unchoke = 1,
    interested = 2,
    not_interested = 3,
    have = 4,
    bitfield = 5,
    request = 6,
    piece = 7,
    cancel = 8,
    port = 9,             // BEP 5 (DHT)
    suggest_piece = 13,   // BEP 6 (fast extension)
    have_all = 14,
    have_none = 15,
    reject_request = 16,
    allowed_fast = 17,
    extended = 20,        // BEP 10
    hash_request = 21,    // BEP 52
    hashes = 22,
    hash_reject = 23,
};

const char* msg_id_name(MsgId id);

// The 68-byte handshake.
struct Handshake {
    std::array<u8, 8> reserved{};
    Hash20 info_hash;
    Hash20 peer_id;

    // Reserved-bit capabilities.
    bool supports_extensions() const { return (reserved[5] & 0x10) != 0; }  // BEP 10
    bool supports_fast() const { return (reserved[7] & 0x04) != 0; }        // BEP 6
    bool supports_dht() const { return (reserved[7] & 0x01) != 0; }         // BEP 5
    bool supports_v2() const { return (reserved[7] & 0x10) != 0; }          // BEP 52 upgrade
    void set_extensions(bool on) { set_bit(5, 0x10, on); }
    void set_fast(bool on) { set_bit(7, 0x04, on); }
    void set_dht(bool on) { set_bit(7, 0x01, on); }
    void set_v2(bool on) { set_bit(7, 0x10, on); }

    bool operator==(const Handshake&) const = default;

private:
    void set_bit(size_t byte, u8 mask, bool on) {
        reserved[byte] = static_cast<u8>(on ? (reserved[byte] | mask) : (reserved[byte] & ~mask));
    }
};

// BEP 52 hash request / reject header (also the header of a `hashes` message).
struct HashRequest {
    Hash32 pieces_root;
    u32 base_layer = 0;
    u32 index = 0;
    u32 length = 0;
    u32 proof_layers = 0;
    bool operator==(const HashRequest&) const = default;
};

// ---- encoders -------------------------------------------------------------
void encode_handshake(Bytes& out, const Handshake& hs);
// The first 48 bytes only (pstr, reserved, info hash). Useful when the peer id
// is sent separately; normally use encode_handshake.
void encode_handshake_prefix(Bytes& out, const std::array<u8, 8>& reserved, const Hash20& info_hash);

void encode_keep_alive(Bytes& out);
void encode_choke(Bytes& out);
void encode_unchoke(Bytes& out);
void encode_interested(Bytes& out);
void encode_not_interested(Bytes& out);
void encode_have(Bytes& out, u32 piece);
void encode_bitfield(Bytes& out, const Bitfield& have);
void encode_request(Bytes& out, u32 piece, u32 begin, u32 length);
void encode_cancel(Bytes& out, u32 piece, u32 begin, u32 length);
// Whole piece message (header + block copied in).
void encode_piece(Bytes& out, u32 piece, u32 begin, ByteSpan block);
// Only the 13-byte header of a piece message carrying `block_length` bytes; the
// caller sends the block itself next (avoids copying disk buffers).
void encode_piece_header(Bytes& out, u32 piece, u32 begin, u32 block_length);
void encode_port(Bytes& out, u16 port);
void encode_suggest_piece(Bytes& out, u32 piece);
void encode_have_all(Bytes& out);
void encode_have_none(Bytes& out);
void encode_reject_request(Bytes& out, u32 piece, u32 begin, u32 length);
void encode_allowed_fast(Bytes& out, u32 piece);
// Extension protocol message: `ext_id` 0 is the extended handshake, otherwise the
// id the *remote* peer assigned to the extension in its handshake "m" dict.
void encode_extended(Bytes& out, u8 ext_id, ByteSpan payload);
void encode_hash_request(Bytes& out, const HashRequest& req);
void encode_hash_reject(Bytes& out, const HashRequest& req);
// `hashes` must be a multiple of 32 bytes (base layer hashes followed by proof hashes).
void encode_hashes(Bytes& out, const HashRequest& req, ByteSpan hashes);

// ---- BEP 6 allowed-fast set ----------------------------------------------
// The canonical allowed-fast set for a peer at `peer_addr`: k distinct piece
// indices (fewer if the torrent has fewer than k pieces). For IPv4 the address is
// masked to /24 as BEP 6 specifies; IPv6 (not covered by BEP 6) is masked to /48
// and all 16 bytes are hashed. v4-mapped IPv6 addresses are treated as IPv4.
std::vector<u32> allowed_fast_set(const IpAddress& peer_addr, const Hash20& info_hash, u32 num_pieces,
                                  u32 k = 10);

}  // namespace mn::wire
