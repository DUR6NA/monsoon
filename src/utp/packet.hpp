// uTP wire format (BEP 29): the 20-byte header, the extension chain and
// 16-bit wrapping sequence arithmetic.
//
//   0       4       8               16              24              32
//   +-------+-------+---------------+---------------+---------------+
//   | type  | ver   | extension     | connection_id                 |
//   +-------+-------+---------------+---------------+---------------+
//   | timestamp_microseconds                                        |
//   +---------------+---------------+---------------+---------------+
//   | timestamp_difference_microseconds                             |
//   +---------------+---------------+---------------+---------------+
//   | wnd_size                                                      |
//   +---------------+---------------+---------------+---------------+
//   | seq_nr                        | ack_nr                        |
//   +---------------+---------------+---------------+---------------+
#pragma once

#include "base/types.hpp"

namespace mn::utp {

enum class PacketType : u8 { data = 0, fin = 1, state = 2, reset = 3, syn = 4 };

inline constexpr u8 kVersion = 1;
inline constexpr size_t kHeaderSize = 20;
inline constexpr u8 kExtNone = 0;
inline constexpr u8 kExtSack = 1;
inline constexpr u8 kExtBits = 2;  // libutp's 8-byte extension bitmask
// Ignorable extension used to pad path-MTU probes up to the probed size. libutp
// and libtorrent skip extension types they do not know (except in the first
// position, see build_packet), so padding a probe lets a lost probe be
// retransmitted unpadded under the same sequence number.
inline constexpr u8 kExtPadding = 0x6D;
// Largest selective-ACK bitmask we emit (256 packets past ack_nr + 1).
inline constexpr size_t kMaxSackBytes = 32;

struct Header {
    PacketType type = PacketType::data;
    u8 extension = kExtNone;  // type of the first extension
    u16 conn_id = 0;
    u32 timestamp_us = 0;
    u32 timestamp_diff_us = 0;
    u32 wnd_size = 0;
    u16 seq_nr = 0;
    u16 ack_nr = 0;
};

struct Packet {
    Header h;
    ByteSpan sack;     // selective-ACK bitmask (first SACK extension), empty if absent
    ByteSpan payload;  // bytes after the extension chain
};

// Parses a datagram. Returns false for anything that is not a well-formed uTP
// version 1 packet (short, wrong version, unknown type, truncated extensions).
bool parse_packet(ByteSpan datagram, Packet& out);

// Bytes the extension chain adds for a SACK of `sack_len` bytes (0 = none) and
// about `padding` bytes of padding (exact except that, without a SACK, padding
// is at least 10 bytes, and a 1-byte remainder becomes 2).
size_t extension_overhead(size_t sack_len, size_t padding);

// Serializes a packet into `out` (replacing its contents). `h.extension` is
// computed from `sack`/`padding`. The first extension is always a type libutp
// accepts there (SACK or extension bits).
void build_packet(Bytes& out, const Header& h, ByteSpan sack, size_t padding, ByteSpan payload);

// 16-bit wrapping sequence numbers.
inline bool seq_less(u16 a, u16 b) { return (static_cast<u16>(a - b) & 0x8000u) != 0; }
inline bool seq_less_eq(u16 a, u16 b) { return a == b || seq_less(a, b); }
inline bool seq_greater(u16 a, u16 b) { return seq_less(b, a); }
// Forward distance from `from` to `to` (mod 2^16).
inline u16 seq_dist(u16 from, u16 to) { return static_cast<u16>(to - from); }

// 32-bit wrapping timestamps / delays.
inline bool wrap_less32(u32 a, u32 b) { return static_cast<i32>(a - b) < 0; }

}  // namespace mn::utp
