#include "wire/messages.hpp"

#include <algorithm>

#include "base/byte_io.hpp"
#include "crypto/sha1.hpp"

namespace mn::wire {

const char* msg_id_name(MsgId id) {
    switch (id) {
        case MsgId::choke: return "choke";
        case MsgId::unchoke: return "unchoke";
        case MsgId::interested: return "interested";
        case MsgId::not_interested: return "not_interested";
        case MsgId::have: return "have";
        case MsgId::bitfield: return "bitfield";
        case MsgId::request: return "request";
        case MsgId::piece: return "piece";
        case MsgId::cancel: return "cancel";
        case MsgId::port: return "port";
        case MsgId::suggest_piece: return "suggest_piece";
        case MsgId::have_all: return "have_all";
        case MsgId::have_none: return "have_none";
        case MsgId::reject_request: return "reject_request";
        case MsgId::allowed_fast: return "allowed_fast";
        case MsgId::extended: return "extended";
        case MsgId::hash_request: return "hash_request";
        case MsgId::hashes: return "hashes";
        case MsgId::hash_reject: return "hash_reject";
    }
    return "unknown";
}

namespace {

// Appends the 4-byte length prefix and the id byte for a message whose payload
// (after the id) is `payload_len` bytes.
void header(Bytes& out, MsgId id, size_t payload_len) {
    u8 h[5];
    store_be32(h, static_cast<u32>(payload_len + 1));
    h[4] = static_cast<u8>(id);
    out.insert(out.end(), h, h + 5);
}

void simple(Bytes& out, MsgId id) { header(out, id, 0); }

void with_index(Bytes& out, MsgId id, u32 piece) {
    u8 m[9];
    store_be32(m, 5);
    m[4] = static_cast<u8>(id);
    store_be32(m + 5, piece);
    out.insert(out.end(), m, m + 9);
}

void with_triple(Bytes& out, MsgId id, u32 piece, u32 begin, u32 length) {
    u8 m[17];
    store_be32(m, 13);
    m[4] = static_cast<u8>(id);
    store_be32(m + 5, piece);
    store_be32(m + 9, begin);
    store_be32(m + 13, length);
    out.insert(out.end(), m, m + 17);
}

void hash_header(Bytes& out, MsgId id, const HashRequest& r, size_t extra) {
    header(out, id, 32 + 16 + extra);
    out.insert(out.end(), r.pieces_root.bytes.begin(), r.pieces_root.bytes.end());
    u8 m[16];
    store_be32(m, r.base_layer);
    store_be32(m + 4, r.index);
    store_be32(m + 8, r.length);
    store_be32(m + 12, r.proof_layers);
    out.insert(out.end(), m, m + 16);
}

}  // namespace

void encode_handshake_prefix(Bytes& out, const std::array<u8, 8>& reserved, const Hash20& info_hash) {
    out.push_back(static_cast<u8>(protocol_name.size()));
    out.insert(out.end(), protocol_name.begin(), protocol_name.end());
    out.insert(out.end(), reserved.begin(), reserved.end());
    out.insert(out.end(), info_hash.bytes.begin(), info_hash.bytes.end());
}

void encode_handshake(Bytes& out, const Handshake& hs) {
    out.reserve(out.size() + handshake_size);
    encode_handshake_prefix(out, hs.reserved, hs.info_hash);
    out.insert(out.end(), hs.peer_id.bytes.begin(), hs.peer_id.bytes.end());
}

void encode_keep_alive(Bytes& out) { out.insert(out.end(), 4, u8{0}); }
void encode_choke(Bytes& out) { simple(out, MsgId::choke); }
void encode_unchoke(Bytes& out) { simple(out, MsgId::unchoke); }
void encode_interested(Bytes& out) { simple(out, MsgId::interested); }
void encode_not_interested(Bytes& out) { simple(out, MsgId::not_interested); }
void encode_have_all(Bytes& out) { simple(out, MsgId::have_all); }
void encode_have_none(Bytes& out) { simple(out, MsgId::have_none); }

void encode_have(Bytes& out, u32 piece) { with_index(out, MsgId::have, piece); }
void encode_suggest_piece(Bytes& out, u32 piece) { with_index(out, MsgId::suggest_piece, piece); }
void encode_allowed_fast(Bytes& out, u32 piece) { with_index(out, MsgId::allowed_fast, piece); }

void encode_bitfield(Bytes& out, const Bitfield& have) {
    ByteSpan b = have.span();
    header(out, MsgId::bitfield, b.size());
    out.insert(out.end(), b.begin(), b.end());
}

void encode_request(Bytes& out, u32 piece, u32 begin, u32 length) {
    with_triple(out, MsgId::request, piece, begin, length);
}
void encode_cancel(Bytes& out, u32 piece, u32 begin, u32 length) {
    with_triple(out, MsgId::cancel, piece, begin, length);
}
void encode_reject_request(Bytes& out, u32 piece, u32 begin, u32 length) {
    with_triple(out, MsgId::reject_request, piece, begin, length);
}

void encode_piece_header(Bytes& out, u32 piece, u32 begin, u32 block_length) {
    u8 m[13];
    store_be32(m, block_length + 9);
    m[4] = static_cast<u8>(MsgId::piece);
    store_be32(m + 5, piece);
    store_be32(m + 9, begin);
    out.insert(out.end(), m, m + 13);
}

void encode_piece(Bytes& out, u32 piece, u32 begin, ByteSpan block) {
    out.reserve(out.size() + 13 + block.size());
    encode_piece_header(out, piece, begin, static_cast<u32>(block.size()));
    out.insert(out.end(), block.begin(), block.end());
}

void encode_port(Bytes& out, u16 port) {
    header(out, MsgId::port, 2);
    out.push_back(static_cast<u8>(port >> 8));
    out.push_back(static_cast<u8>(port));
}

void encode_extended(Bytes& out, u8 ext_id, ByteSpan payload) {
    header(out, MsgId::extended, 1 + payload.size());
    out.push_back(ext_id);
    out.insert(out.end(), payload.begin(), payload.end());
}

void encode_hash_request(Bytes& out, const HashRequest& req) { hash_header(out, MsgId::hash_request, req, 0); }
void encode_hash_reject(Bytes& out, const HashRequest& req) { hash_header(out, MsgId::hash_reject, req, 0); }
void encode_hashes(Bytes& out, const HashRequest& req, ByteSpan hashes) {
    hash_header(out, MsgId::hashes, req, hashes.size());
    out.insert(out.end(), hashes.begin(), hashes.end());
}

std::vector<u32> allowed_fast_set(const IpAddress& peer_addr, const Hash20& info_hash, u32 num_pieces, u32 k) {
    std::vector<u32> set;
    if (num_pieces == 0 || k == 0) return set;
    if (k >= num_pieces) {  // every piece is allowed fast
        set.resize(num_pieces);
        for (u32 i = 0; i < num_pieces; ++i) set[i] = i;
        return set;
    }
    set.reserve(k);
    std::vector<bool> seen;  // only for unusually large k; small sets use a linear scan
    if (k > 64) seen.assign(num_pieces, false);
    auto insert = [&](u32 index) {
        if (k > 64) {
            if (seen[index]) return;
            seen[index] = true;
        } else if (std::find(set.begin(), set.end(), index) != set.end()) {
            return;
        }
        set.push_back(index);
    };

    // x = masked address || info hash
    u8 x[36];
    size_t xlen;
    IpAddress a = peer_addr.unmapped();
    if (a.is_v4()) {
        std::copy_n(a.bytes().begin(), 4, x);
        x[3] = 0;  // 0xFFFFFF00 & ip
        xlen = 4;
    } else {
        std::copy_n(a.bytes().begin(), 16, x);
        std::fill(x + 6, x + 16, u8{0});  // /48
        xlen = 16;
    }
    std::copy(info_hash.bytes.begin(), info_hash.bytes.end(), x + xlen);
    xlen += 20;

    Hash20 h = crypto::sha1(ByteSpan(x, xlen));
    while (set.size() < k) {
        for (size_t i = 0; i < 5 && set.size() < k; ++i) {
            u32 y = load_be32(h.bytes.data() + i * 4);
            insert(y % num_pieces);
        }
        if (set.size() < k) h = crypto::sha1(h.span());
    }
    return set;
}

}  // namespace mn::wire
