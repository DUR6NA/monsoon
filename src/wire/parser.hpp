// Incremental, allocation-free (in steady state) peer wire stream parser.
//
// Bytes arrive in arbitrary chunks; complete messages come out one at a time:
//
//   parser.feed(bytes);                 // or: auto buf = parser.prepare(n); recv into buf; parser.commit(got);
//   Message m;
//   while (true) {
//       auto r = parser.next(m);
//       if (r == ParseStatus::need_more) break;
//       if (r == ParseStatus::error) { disconnect(parser.error()); break; }
//       handle(m);
//   }
//
// The pull style lets the engine react between messages: after the
// `handshake_info_hash` event of an incoming connection it can look up the
// torrent, call set_num_pieces() and send its own handshake before the peer's
// bitfield (which may already be buffered) is parsed.
//
// Lifetime: Message::payload points into the parser's receive buffer. It stays
// valid until the next call to feed(), prepare() or reset() (all messages parsed
// between two feeds stay valid together). Copy what you need to keep.
//
// Hostile input: every length is checked against a per-type cap as soon as the
// 5-byte header is available, before anything is buffered, so a peer cannot
// make the parser allocate more than its largest allowed message.
#pragma once

#include <string>

#include "base/error.hpp"
#include "base/types.hpp"
#include "wire/messages.hpp"

namespace mn::wire {

enum class MessageType : u8 {
    // Handshake events (only when the parser expects a handshake).
    handshake_info_hash,  // pstr, reserved bits and info hash received (48 bytes)
    handshake,            // peer id received too; full handshake available via handshake()
    keep_alive,
    choke,
    unchoke,
    interested,
    not_interested,
    have,
    bitfield,
    request,
    piece,
    cancel,
    port,
    suggest_piece,
    have_all,
    have_none,
    reject_request,
    allowed_fast,
    extended,
    hash_request,
    hashes,
    hash_reject,
    unknown,  // unrecognised message id (BEP 3: ignore); raw_id/payload are set
};

const char* message_type_name(MessageType t);

struct Message {
    MessageType type = MessageType::keep_alive;
    u8 raw_id = 0;      // wire id (meaningful for every non-handshake, non-keep-alive message)
    u8 ext_id = 0;      // extended: extension message id (0 = extended handshake)
    u16 port = 0;       // port
    u32 index = 0;      // have/request/piece/cancel/suggest/reject/allowed_fast: piece index
    u32 begin = 0;      // request/piece/cancel/reject: byte offset within the piece
    u32 length = 0;     // request/cancel/reject: requested length; piece: payload.size()
    HashRequest hash;   // hash_request/hash_reject/hashes
    // bitfield: raw bitfield bytes; piece: block data; extended: payload after the
    // ext id byte; hashes: the hash list (multiple of 32 bytes); unknown: body.
    ByteSpan payload;
};

struct ParserLimits {
    u32 max_block = block_size;           // largest accepted piece payload
    u32 max_extended = 1024 * 1024;       // extended payload (after the ext id)
    u32 max_hashes = 32 * (8192 + 64);    // BEP 52 hashes list bytes
    u32 max_unknown = 64 * 1024;          // body of unrecognised messages
    u32 max_pieces_unknown = 1u << 23;    // bitfield cap while num_pieces is unknown (magnet)
};

enum class ParseStatus : u8 { message, need_more, error };

class Parser {
public:
    // `expect_handshake`: the stream starts with the 68-byte handshake (normal
    // case). Pass false if the handshake was consumed elsewhere.
    explicit Parser(bool expect_handshake = true, ParserLimits limits = {});

    // Number of pieces in the torrent, once known. Enables exact bitfield length
    // checks and piece-index range checks. 0 = unknown (magnet link without metadata).
    void set_num_pieces(u32 n) { num_pieces_ = n; }
    u32 num_pieces() const { return num_pieces_; }
    const ParserLimits& limits() const { return limits_; }
    void set_limits(const ParserLimits& l) { limits_ = l; }

    // Append received bytes (copied into the internal buffer).
    void feed(ByteSpan data);
    // Zero-copy receive: returns at least `n` writable bytes at the end of the
    // buffer; read from the socket into it, then commit() the count received.
    // The span stays valid until commit() / feed() / reset().
    MutByteSpan prepare(size_t n);
    void commit(size_t n);

    // Parse the next complete message.
    ParseStatus next(Message& out);
    // Convenience: feed and parse every complete message into `out` (appended).
    // Returns the protocol error, if any (messages before it are still appended).
    Error feed(ByteSpan data, std::vector<Message>& out);

    bool failed() const { return static_cast<bool>(error_); }
    const Error& error() const { return error_; }
    // Handshake fields received so far (info hash valid after handshake_info_hash,
    // peer id after handshake).
    const Handshake& handshake() const { return hs_; }
    bool handshake_done() const { return stage_ == Stage::messages; }
    size_t buffered() const { return wr_ - rd_; }

    // Drop all state and buffered bytes; start over (handshake expectation as given).
    void reset(bool expect_handshake);

private:
    enum class Stage : u8 { handshake_head, handshake_peer_id, messages };
    ParseStatus fail(std::string detail);
    ParseStatus parse_body(u8 id, ByteSpan body, Message& out);
    u32 max_length_for(u8 id) const;  // max message length (id byte included)

    ParserLimits limits_;
    Stage stage_;
    u32 num_pieces_ = 0;
    Bytes buf_;
    size_t rd_ = 0, wr_ = 0;
    Handshake hs_;
    Error error_;
};

}  // namespace mn::wire
