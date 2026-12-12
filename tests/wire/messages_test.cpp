#include <cstring>
#include <string>
#include <vector>

#include "base/byte_io.hpp"
#include "base/random.hpp"
#include "base/test.hpp"
#include "wire/messages.hpp"
#include "wire/parser.hpp"

using namespace mn;
using namespace mn::wire;

namespace {

Hash20 h20(u8 fill) {
    Hash20 h;
    h.bytes.fill(fill);
    return h;
}

Handshake sample_handshake() {
    Handshake hs;
    hs.set_extensions(true);
    hs.set_fast(true);
    hs.set_dht(true);
    hs.info_hash = h20(0xAB);
    std::memcpy(hs.peer_id.bytes.data(), "-MN0100-abcdefghijkl", 20);
    return hs;
}

// Parses everything in `bytes` (fed in one go) and returns the messages.
std::vector<Message> parse_all(Parser& p, ByteSpan bytes, Error* err = nullptr) {
    std::vector<Message> out;
    Error e = p.feed(bytes, out);
    if (err) *err = e;
    return out;
}

// Expects exactly one message of `type` from `bytes` on a post-handshake parser.
Message one(const Bytes& bytes, MessageType type, u32 num_pieces = 0) {
    Parser p(false);
    p.set_num_pieces(num_pieces);
    Error err;
    auto msgs = parse_all(p, bytes, &err);
    CHECK(!err);
    REQUIRE(msgs.size() == 1);
    CHECK(msgs[0].type == type);
    return msgs[0];
}

// Expects a protocol error for `bytes`.
void rejects(const Bytes& bytes, u32 num_pieces = 0) {
    Parser p(false);
    p.set_num_pieces(num_pieces);
    Error err;
    parse_all(p, bytes, &err);
    CHECK(err == Errc::protocol_error);
    CHECK(p.failed());
    Message m;
    CHECK(p.next(m) == ParseStatus::error);  // sticky
}

Bytes raw(u32 len, u8 id, std::initializer_list<u8> body) {
    Bytes b(4);
    store_be32(b.data(), len);
    b.push_back(id);
    b.insert(b.end(), body.begin(), body.end());
    return b;
}

}  // namespace

TEST(wire_handshake_roundtrip_and_bits) {
    Handshake hs = sample_handshake();
    CHECK(hs.supports_extensions());
    CHECK(hs.supports_fast());
    CHECK(hs.supports_dht());
    CHECK(!hs.supports_v2());
    CHECK_EQ(hs.reserved[5], 0x10);
    CHECK_EQ(hs.reserved[7], 0x05);
    hs.set_v2(true);
    CHECK_EQ(hs.reserved[7], 0x15);
    hs.set_dht(false);
    CHECK_EQ(hs.reserved[7], 0x14);
    hs.set_dht(true);

    Bytes b;
    encode_handshake(b, hs);
    REQUIRE(b.size() == handshake_size);
    CHECK_EQ(b[0], 19);
    CHECK(std::memcmp(b.data() + 1, "BitTorrent protocol", 19) == 0);

    Parser p;
    auto msgs = parse_all(p, b);
    REQUIRE(msgs.size() == 2);
    CHECK(msgs[0].type == MessageType::handshake_info_hash);
    CHECK(msgs[1].type == MessageType::handshake);
    CHECK(p.handshake() == hs);
    CHECK(p.handshake_done());
}

TEST(wire_handshake_incoming_info_hash_first) {
    // Incoming connection: the info hash must be available before the peer id,
    // so the engine can pick the torrent (and its piece count) and reply.
    Handshake hs = sample_handshake();
    Bytes b;
    encode_handshake(b, hs);
    Bytes bf;
    Bitfield have(20);
    have.set(3);
    encode_bitfield(bf, have);
    b.insert(b.end(), bf.begin(), bf.end());

    Parser p;
    Message m;
    p.feed(ByteSpan(b.data(), 47));
    CHECK(p.next(m) == ParseStatus::need_more);
    p.feed(ByteSpan(b.data() + 47, b.size() - 47));
    REQUIRE(p.next(m) == ParseStatus::message);
    REQUIRE(m.type == MessageType::handshake_info_hash);
    CHECK(p.handshake().info_hash == hs.info_hash);
    CHECK(p.handshake().supports_fast());
    // Engine looked up the torrent: now it knows the piece count.
    p.set_num_pieces(20);
    REQUIRE(p.next(m) == ParseStatus::message);
    CHECK(m.type == MessageType::handshake);
    CHECK(p.handshake().peer_id == hs.peer_id);
    REQUIRE(p.next(m) == ParseStatus::message);
    CHECK(m.type == MessageType::bitfield);
    CHECK_EQ(m.payload.size(), size_t{3});
    CHECK(Bitfield::from_bytes(m.payload, 20).get(3));
    CHECK(p.next(m) == ParseStatus::need_more);
}

TEST(wire_handshake_rejects_garbage_early) {
    {
        Parser p;
        Message m;
        u8 b[1] = {0x12};
        p.feed(ByteSpan(b, 1));
        CHECK(p.next(m) == ParseStatus::error);
    }
    {
        Parser p;
        Message m;
        const char* s = "\x13" "BitTorrent protocoX";
        p.feed(as_bytes(std::string_view(s, 20)));
        CHECK(p.next(m) == ParseStatus::error);
        CHECK(p.error() == Errc::protocol_error);
    }
    {  // rejected after only a few bytes, before 68 are buffered
        Parser p;
        Message m;
        p.feed(as_bytes(std::string_view("\x13" "BitTorrent prot", 15)));
        CHECK(p.next(m) == ParseStatus::need_more);
        p.feed(as_bytes(std::string_view("ZZ", 2)));
        CHECK(p.next(m) == ParseStatus::error);
    }
    {  // encrypted (random) bytes
        Parser p;
        Message m;
        u8 b[68];
        random_bytes(b);
        b[0] = 0x55;
        p.feed(b);
        CHECK(p.next(m) == ParseStatus::error);
    }
}

TEST(wire_messages_roundtrip_all) {
    const u32 n = 100;
    Bytes b;
    encode_keep_alive(b);
    encode_choke(b);
    encode_unchoke(b);
    encode_interested(b);
    encode_not_interested(b);
    encode_have(b, 42);
    Bitfield have(n);
    have.set(0);
    have.set(99);
    encode_bitfield(b, have);
    encode_request(b, 7, 16384, 16384);
    Bytes block(16384);
    for (size_t i = 0; i < block.size(); ++i) block[i] = static_cast<u8>(i * 7);
    encode_piece(b, 7, 16384, block);
    encode_cancel(b, 7, 16384, 16384);
    encode_port(b, 6881);
    encode_suggest_piece(b, 5);
    encode_have_all(b);
    encode_have_none(b);
    encode_reject_request(b, 8, 0, 1000);
    encode_allowed_fast(b, 99);
    encode_extended(b, 3, as_bytes("d1:ai1ee"));
    HashRequest hr;
    hr.pieces_root.bytes.fill(0x5A);
    hr.base_layer = 2;
    hr.index = 512;
    hr.length = 512;
    hr.proof_layers = 9;
    encode_hash_request(b, hr);
    Bytes hashes(32 * 3, 0xEE);
    encode_hashes(b, hr, hashes);
    encode_hash_reject(b, hr);
    Bytes hdr;
    encode_piece_header(hdr, 1, 0, 3);
    b.insert(b.end(), hdr.begin(), hdr.end());
    b.push_back(1);
    b.push_back(2);
    b.push_back(3);

    // Feed in tiny random chunks to exercise reassembly.
    Parser p(false);
    p.set_num_pieces(n);
    std::vector<Message> msgs;
    size_t pos = 0;
    while (pos < b.size()) {
        size_t chunk = std::min<size_t>(1 + random_range(0, 700), b.size() - pos);
        p.feed(ByteSpan(b.data() + pos, chunk));
        pos += chunk;
        Message m;
        while (p.next(m) == ParseStatus::message) {
            // Payloads are only valid until the next feed: check them right here.
            if (m.type == MessageType::piece && m.index == 7) {
                CHECK(m.payload.size() == block.size());
                CHECK(std::memcmp(m.payload.data(), block.data(), block.size()) == 0);
            }
            if (m.type == MessageType::hashes) {
                CHECK_EQ(m.payload.size(), size_t{96});
                CHECK_EQ(m.payload[95], 0xEE);
            }
            if (m.type == MessageType::extended) CHECK(as_string_view(m.payload) == "d1:ai1ee");
            if (m.type == MessageType::bitfield) {
                Bitfield got = Bitfield::from_bytes(m.payload, n);
                CHECK(got == have);
            }
            if (m.type == MessageType::piece && m.index == 1) {
                CHECK_EQ(m.payload.size(), size_t{3});
                CHECK_EQ(m.payload[2], 3);
            }
            m.payload = {};
            msgs.push_back(m);
        }
        CHECK(!p.failed());
    }
    REQUIRE(msgs.size() == 21);
    size_t i = 0;
    CHECK(msgs[i++].type == MessageType::keep_alive);
    CHECK(msgs[i++].type == MessageType::choke);
    CHECK(msgs[i++].type == MessageType::unchoke);
    CHECK(msgs[i++].type == MessageType::interested);
    CHECK(msgs[i++].type == MessageType::not_interested);
    CHECK(msgs[i].type == MessageType::have);
    CHECK_EQ(msgs[i++].index, 42u);
    CHECK(msgs[i++].type == MessageType::bitfield);
    CHECK(msgs[i].type == MessageType::request);
    CHECK_EQ(msgs[i].index, 7u);
    CHECK_EQ(msgs[i].begin, 16384u);
    CHECK_EQ(msgs[i++].length, 16384u);
    CHECK(msgs[i].type == MessageType::piece);
    CHECK_EQ(msgs[i].begin, 16384u);
    CHECK_EQ(msgs[i++].length, 16384u);
    CHECK(msgs[i++].type == MessageType::cancel);
    CHECK(msgs[i].type == MessageType::port);
    CHECK_EQ(msgs[i++].port, u16{6881});
    CHECK(msgs[i].type == MessageType::suggest_piece);
    CHECK_EQ(msgs[i++].index, 5u);
    CHECK(msgs[i++].type == MessageType::have_all);
    CHECK(msgs[i++].type == MessageType::have_none);
    CHECK(msgs[i].type == MessageType::reject_request);
    CHECK_EQ(msgs[i].index, 8u);
    CHECK_EQ(msgs[i++].length, 1000u);
    CHECK(msgs[i].type == MessageType::allowed_fast);
    CHECK_EQ(msgs[i++].index, 99u);
    CHECK(msgs[i].type == MessageType::extended);
    CHECK_EQ(msgs[i++].ext_id, 3);
    CHECK(msgs[i].type == MessageType::hash_request);
    CHECK(msgs[i++].hash == hr);
    CHECK(msgs[i].type == MessageType::hashes);
    CHECK(msgs[i++].hash == hr);
    CHECK(msgs[i].type == MessageType::hash_reject);
    CHECK(msgs[i++].hash == hr);
    CHECK(msgs[i].type == MessageType::piece);
    CHECK_EQ(msgs[i++].index, 1u);
    CHECK_EQ(i, msgs.size());
    CHECK_EQ(p.buffered(), size_t{0});
}

TEST(wire_payloads_valid_until_next_feed) {
    Bytes b;
    encode_extended(b, 1, as_bytes("first"));
    encode_extended(b, 2, as_bytes("second"));
    Parser p(false);
    std::vector<Message> msgs;
    CHECK(!p.feed(b, msgs));
    REQUIRE(msgs.size() == 2);
    // Both spans are still intact after parsing both messages.
    CHECK(as_string_view(msgs[0].payload) == "first");
    CHECK(as_string_view(msgs[1].payload) == "second");
}

TEST(wire_zero_copy_prepare_commit) {
    Bytes b;
    encode_have(b, 3);
    encode_request(b, 1, 2, 3);
    Parser p(false);
    size_t pos = 0;
    std::vector<MessageType> types;
    while (pos < b.size()) {
        MutByteSpan buf = p.prepare(5);
        CHECK(buf.size() >= 5);
        size_t n = std::min<size_t>(5, b.size() - pos);
        std::memcpy(buf.data(), b.data() + pos, n);
        p.commit(n);
        pos += n;
        Message m;
        while (p.next(m) == ParseStatus::message) types.push_back(m.type);
    }
    REQUIRE(types.size() == 2);
    CHECK(types[0] == MessageType::have);
    CHECK(types[1] == MessageType::request);
}

TEST(wire_rejects_malformed_fixed_lengths) {
    rejects(raw(2, 0, {0}));                 // choke with payload
    rejects(raw(2, 1, {0}));                 // unchoke
    rejects(raw(2, 2, {0}));                 // interested
    rejects(raw(2, 3, {0}));                 // not interested
    rejects(raw(4, 4, {0, 0, 1}));           // have too short
    rejects(raw(6, 4, {0, 0, 0, 1, 0}));     // have too long
    rejects(raw(12, 6, {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}));  // request short
    rejects(raw(14, 8, {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}));  // cancel long
    rejects(raw(12, 16, {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}));  // reject short
    rejects(raw(2, 9, {1}));                 // port short
    rejects(raw(4, 13, {0, 0, 0}));          // suggest short
    rejects(raw(2, 14, {0}));                // have_all with payload
    rejects(raw(2, 15, {0}));                // have_none with payload
    rejects(raw(4, 17, {0, 0, 0}));          // allowed_fast short
    rejects(raw(8, 7, {0, 0, 0, 1, 0, 0, 0}));  // piece without full header
    rejects(raw(1, 20, {}));                 // extended without ext id
    rejects(raw(1, 5, {}));                  // empty bitfield, piece count unknown
    {
        Bytes b = raw(49, 21, {});
        b.resize(4 + 48);  // hash request one byte short
        store_be32(b.data(), 48);
        rejects(b);
    }
    {
        Bytes b = raw(49 + 31, 22, {});
        b.resize(4 + 49 + 31);  // hashes not a multiple of 32
        rejects(b);
    }
}

TEST(wire_rejects_oversized_before_buffering) {
    // The length check happens as soon as the 5-byte header is in.
    {
        Bytes b = raw(16384 + 9 + 1, 7, {});
        Parser p(false);
        Message m;
        p.feed(b);
        CHECK(p.next(m) == ParseStatus::error);
        CHECK(p.buffered() < 100);
    }
    {
        Bytes b = raw(0xFFFFFFFFu, 20, {});
        rejects(b);
    }
    {
        Bytes b = raw(1024 * 1024 + 3, 20, {0});
        rejects(b);
    }
    {  // unknown message: allowed up to the cap, rejected above it
        Bytes ok = raw(1 + 10, 99, {1, 2, 3, 4, 5, 6, 7, 8, 9, 10});
        Message m = one(ok, MessageType::unknown);
        CHECK_EQ(m.raw_id, 99);
        CHECK_EQ(m.payload.size(), size_t{10});
        rejects(raw(64 * 1024 + 2, 99, {}));
    }
    {  // a configured larger block size is accepted
        ParserLimits lim;
        lim.max_block = 32 * 1024;
        Parser p(false, lim);
        Bytes b;
        Bytes block(32 * 1024, 1);
        encode_piece(b, 0, 0, block);
        std::vector<Message> msgs;
        CHECK(!p.feed(b, msgs));
        CHECK_EQ(msgs.size(), size_t{1});
    }
}

TEST(wire_rejects_bad_bitfield_and_index) {
    const u32 n = 20;  // 3 bytes
    Bitfield bf(n);
    Bytes good;
    encode_bitfield(good, bf);
    one(good, MessageType::bitfield, n);
    rejects(raw(1 + 2, 5, {0, 0}), n);
    rejects(raw(1 + 4, 5, {0, 0, 0, 0}), n);
    // ceil(num_pieces / 8) is also the hard cap: a huge bitfield is rejected immediately
    rejects(raw(1 + 100000, 5, {}), n);

    Bytes have;
    encode_have(have, n);  // index == num_pieces
    rejects(have, n);
    one(have, MessageType::have, 0);  // unknown piece count: passes
    Bytes req;
    encode_request(req, 1000, 0, 16384);
    rejects(req, n);
    Bytes piece;
    encode_piece(piece, 25, 0, as_bytes("x"));
    rejects(piece, n);
    Bytes af;
    encode_allowed_fast(af, 21);
    rejects(af, n);
}

TEST(wire_keep_alives_and_partial_headers) {
    Parser p(false);
    Message m;
    u8 two[2] = {0, 0};
    p.feed(two);
    CHECK(p.next(m) == ParseStatus::need_more);
    p.feed(two);
    REQUIRE(p.next(m) == ParseStatus::message);
    CHECK(m.type == MessageType::keep_alive);
    u8 hdr[4] = {0, 0, 0, 5};
    p.feed(hdr);
    CHECK(p.next(m) == ParseStatus::need_more);
    u8 rest[5] = {4, 0, 0, 0, 9};
    p.feed(rest);
    REQUIRE(p.next(m) == ParseStatus::message);
    CHECK(m.type == MessageType::have);
    CHECK_EQ(m.index, 9u);
    p.reset(true);
    CHECK(!p.handshake_done());
    CHECK_EQ(p.buffered(), size_t{0});
}

TEST(wire_fuzz_parser_never_crashes) {
    // Random bytes: the parser either reports an error or keeps asking for more,
    // and never buffers more than its largest allowed message plus one chunk.
    for (int round = 0; round < 300; ++round) {
        Parser p(round % 2 == 0);
        p.set_num_pieces(round % 3 == 0 ? 0 : 1000);
        Message m;
        for (int i = 0; i < 20 && !p.failed(); ++i) {
            Bytes chunk(random_range(1, 2000));
            random_bytes(chunk);
            if (round % 2 && random_range(0, 1)) chunk[0] = 0;  // make plausible lengths likelier
            p.feed(chunk);
            while (p.next(m) == ParseStatus::message) {
            }
            CHECK(p.buffered() <= 1024 * 1024 + 2 + 4 + 2000);
        }
    }
}

TEST(wire_allowed_fast_bep6_vectors) {
    Hash20 ih = h20(0xAA);
    auto ip = IpAddress::v4(80, 4, 4, 200);
    std::vector<u32> k7 = allowed_fast_set(ip, ih, 1313, 7);
    CHECK(k7 == (std::vector<u32>{1059, 431, 808, 1217, 287, 376, 1188}));
    std::vector<u32> k9 = allowed_fast_set(ip, ih, 1313, 9);
    CHECK(k9 == (std::vector<u32>{1059, 431, 808, 1217, 287, 376, 1188, 353, 508}));
    // Same /24 -> same set; v4-mapped v6 treated as v4.
    CHECK(allowed_fast_set(IpAddress::v4(80, 4, 4, 1), ih, 1313, 7) == k7);
    auto mapped = IpAddress::parse("::ffff:80.4.4.200");
    REQUIRE(mapped.has_value());
    CHECK(allowed_fast_set(*mapped, ih, 1313, 7) == k7);
    // Small torrents: every piece.
    CHECK(allowed_fast_set(ip, ih, 5, 10) == (std::vector<u32>{0, 1, 2, 3, 4}));
    CHECK(allowed_fast_set(ip, ih, 0, 10).empty());
    // IPv6: distinct, in range, stable within the /48.
    auto v6a = *IpAddress::parse("2001:db8:1:2::1");
    auto v6b = *IpAddress::parse("2001:db8:1:ffff::9");
    auto s6 = allowed_fast_set(v6a, ih, 5000, 10);
    CHECK_EQ(s6.size(), size_t{10});
    CHECK(s6 == allowed_fast_set(v6b, ih, 5000, 10));
    for (u32 x : s6) CHECK(x < 5000);
    // Large k uses the bitmap path; still distinct.
    auto big = allowed_fast_set(ip, ih, 1000, 500);
    CHECK_EQ(big.size(), size_t{500});
    std::vector<bool> seen(1000);
    for (u32 x : big) {
        CHECK(!seen[x]);
        seen[x] = true;
    }
}
