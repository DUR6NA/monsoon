#include "utp/packet.hpp"

#include <algorithm>

#include "base/byte_io.hpp"

namespace mn::utp {

bool parse_packet(ByteSpan d, Packet& out) {
    if (d.size() < kHeaderSize) return false;
    const u8 type = static_cast<u8>(d[0] >> 4);
    const u8 version = static_cast<u8>(d[0] & 0x0F);
    if (version != kVersion || type > static_cast<u8>(PacketType::syn)) return false;

    out = Packet{};
    out.h.type = static_cast<PacketType>(type);
    out.h.extension = d[1];
    out.h.conn_id = load_be16(d.data() + 2);
    out.h.timestamp_us = load_be32(d.data() + 4);
    out.h.timestamp_diff_us = load_be32(d.data() + 8);
    out.h.wnd_size = load_be32(d.data() + 12);
    out.h.seq_nr = load_be16(d.data() + 16);
    out.h.ack_nr = load_be16(d.data() + 18);

    // Extension chain: [next type][len][len bytes]... Every iteration consumes at
    // least two bytes, so the loop is bounded by the datagram size.
    size_t pos = kHeaderSize;
    u8 ext = out.h.extension;
    while (ext != kExtNone) {
        if (d.size() - pos < 2) return false;
        const u8 next = d[pos];
        const size_t len = d[pos + 1];
        pos += 2;
        if (d.size() - pos < len) return false;
        if (ext == kExtSack && out.sack.empty() && len > 0) out.sack = d.subspan(pos, len);
        pos += len;
        ext = next;
    }
    out.payload = d.subspan(pos);
    return true;
}

namespace {

struct Chunk {
    u8 type;
    u8 len;
};

// Lays out the extension chain for a SACK and `padding` bytes of padding.
size_t plan_extensions(size_t sack_len, size_t padding, Chunk (&out)[72]) {
    size_t n = 0;
    if (sack_len) out[n++] = Chunk{kExtSack, static_cast<u8>(sack_len)};
    size_t left = padding;
    if (left > 0 && sack_len == 0) {
        // libutp treats a packet whose *first* extension type is >= 3 as an
        // unsupported version and drops it, so padding starts with libutp's
        // 8-byte "extension bits" record (all zero: no extensions).
        out[n++] = Chunk{kExtBits, 8};
        left = left > 10 ? left - 10 : 0;
    }
    if (left == 1) left = 2;  // an extension is at least 2 bytes: overshoot by one
    while (left >= 2 && n < std::size(out)) {
        size_t take = std::min(left, size_t{257});
        if (left - take == 1) --take;
        out[n++] = Chunk{kExtPadding, static_cast<u8>(take - 2)};
        left -= take;
    }
    return n;
}

}  // namespace

size_t extension_overhead(size_t sack_len, size_t padding) {
    Chunk chunks[72];
    const size_t n = plan_extensions(std::min(sack_len, size_t{255}), padding, chunks);
    size_t total = 0;
    for (size_t i = 0; i < n; ++i) total += 2 + size_t{chunks[i].len};
    return total;
}

void build_packet(Bytes& out, const Header& h, ByteSpan sack, size_t padding, ByteSpan payload) {
    sack = sack.first(std::min(sack.size(), size_t{255}));
    Chunk chunks[72];
    const size_t n = plan_extensions(sack.size(), padding, chunks);
    size_t ext_bytes = 0;
    for (size_t i = 0; i < n; ++i) ext_bytes += 2 + size_t{chunks[i].len};
    out.resize(kHeaderSize + ext_bytes + payload.size());
    u8* p = out.data();

    p[0] = static_cast<u8>((static_cast<u8>(h.type) << 4) | kVersion);
    p[1] = n ? chunks[0].type : kExtNone;
    store_be16(p + 2, h.conn_id);
    store_be32(p + 4, h.timestamp_us);
    store_be32(p + 8, h.timestamp_diff_us);
    store_be32(p + 12, h.wnd_size);
    store_be16(p + 16, h.seq_nr);
    store_be16(p + 18, h.ack_nr);
    size_t pos = kHeaderSize;
    for (size_t i = 0; i < n; ++i) {
        p[pos] = i + 1 < n ? chunks[i + 1].type : kExtNone;
        p[pos + 1] = chunks[i].len;
        if (chunks[i].type == kExtSack) {
            std::copy(sack.begin(), sack.end(), p + pos + 2);
        } else {
            std::fill(p + pos + 2, p + pos + 2 + chunks[i].len, u8{0});
        }
        pos += 2 + size_t{chunks[i].len};
    }
    if (!payload.empty()) std::copy(payload.begin(), payload.end(), p + pos);
}

}  // namespace mn::utp
