#include <cstring>
#include <set>
#include <string>
#include <vector>

#include "base/bencode.hpp"
#include "base/test.hpp"
#include "wire/extensions.hpp"
#include "wire/messages.hpp"
#include "wire/parser.hpp"

using namespace mn;
using namespace mn::wire;

namespace {

// Encoded extended message -> (ext id, payload copy) via the real parser.
std::pair<u8, Bytes> reparse(const Bytes& wire) {
    Parser p(false);
    std::vector<Message> msgs;
    Error e = p.feed(wire, msgs);
    CHECK(!e);
    REQUIRE(msgs.size() == 1);
    REQUIRE(msgs[0].type == MessageType::extended);
    return {msgs[0].ext_id, Bytes(msgs[0].payload.begin(), msgs[0].payload.end())};
}

Hash20 id_of(std::string_view s) {
    Hash20 h;
    std::memcpy(h.bytes.data(), s.data(), std::min<size_t>(s.size(), 20));
    return h;
}

}  // namespace

TEST(wire_ext_handshake_roundtrip) {
    ExtendedHandshake hs;
    hs.set_id(ext::ut_metadata_name, ext::ut_metadata);
    hs.set_id(ext::ut_pex_name, ext::ut_pex);
    hs.set_id(ext::ut_holepunch_name, ext::ut_holepunch);
    hs.set_id(ext::lt_donthave_name, ext::lt_donthave);
    hs.set_id(ext::upload_only_name, ext::upload_only);
    hs.listen_port = u16{51413};
    hs.client = "Monsoon 0.1.0";
    hs.your_ip = IpAddress::v4(203, 0, 113, 7);
    hs.ipv4 = IpAddress::v4(198, 51, 100, 1);
    hs.ipv6 = *IpAddress::parse("2001:db8::5");
    hs.reqq = 500;
    hs.metadata_size = 31337;
    hs.upload_only = true;
    hs.complete_ago = 12;
    hs.prefers_encryption = true;

    Bytes wire;
    encode_extended_handshake(wire, hs);
    auto [id, payload] = reparse(wire);
    CHECK_EQ(id, ext::handshake);

    ExtendedHandshake got;
    REQUIRE(!parse_extended_handshake(payload, got));
    CHECK_EQ(got.id_of("ut_metadata"), ext::ut_metadata);
    CHECK_EQ(got.id_of("ut_pex"), ext::ut_pex);
    CHECK_EQ(got.id_of("ut_holepunch"), ext::ut_holepunch);
    CHECK_EQ(got.id_of("lt_donthave"), ext::lt_donthave);
    CHECK_EQ(got.id_of("upload_only"), ext::upload_only);
    CHECK_EQ(got.id_of("nope"), 0);
    CHECK(got.listen_port == std::optional<u16>(u16{51413}));
    CHECK_EQ(got.client, std::string("Monsoon 0.1.0"));
    CHECK(got.your_ip == hs.your_ip);
    CHECK(got.ipv4 == hs.ipv4);
    CHECK(got.ipv6 == hs.ipv6);
    CHECK(got.reqq == std::optional<u32>(500));
    CHECK(got.metadata_size == std::optional<u64>(31337));
    CHECK(got.upload_only);
    CHECK(got.complete_ago == std::optional<i64>(12));
    CHECK(got.prefers_encryption == std::optional<bool>(true));
    CHECK(got.dict.is_dict());
}

TEST(wire_ext_handshake_real_world_and_hostile) {
    // libtorrent/qBittorrent style handshake (keys sorted, extra keys present).
    std::string lt =
        "d12:complete_agoi-1e1:md11:lt_donthavei7e10:share_modei8e11:upload_onlyi3e12:ut_holepunchi4e11:"
        "ut_metadatai2e6:ut_pexi1ee13:metadata_sizei5133e1:pi6881e4:reqqi500e11:upload_onlyi0e1:v17:"
        "qBittorrent/4.6.56:yourip4:";
    lt += std::string("\x7f\x00\x00\x01", 4);
    lt += "e";
    ExtendedHandshake hs;
    REQUIRE(!parse_extended_handshake(as_bytes(lt), hs));
    CHECK_EQ(hs.id_of("ut_metadata"), 2);
    CHECK_EQ(hs.id_of("share_mode"), 8);
    CHECK(hs.metadata_size == std::optional<u64>(5133));
    CHECK(hs.listen_port == std::optional<u16>(u16{6881}));
    CHECK_EQ(hs.client, std::string("qBittorrent/4.6.5"));
    CHECK(hs.your_ip == std::optional<IpAddress>(IpAddress::loopback_v4()));
    CHECK(!hs.upload_only);
    CHECK(hs.complete_ago == std::optional<i64>(-1));

    // Transmission: an update that disables ut_pex (id 0).
    ExtendedHandshake upd;
    REQUIRE(!parse_extended_handshake(as_bytes("d1:md6:ut_pexi0eee"), upd));
    REQUIRE(upd.m.size() == 1);
    CHECK_EQ(upd.id_of("ut_pex"), 0);

    // Hostile values are ignored rather than trusted.
    std::string bad =
        "d1:md1:ai256e1:bi-1e1:c3:xyze1:pi70000e4:reqqi-5e13:metadata_sizei-10e6:yourip3:abce";
    ExtendedHandshake h2;
    REQUIRE(!parse_extended_handshake(as_bytes(bad), h2));
    CHECK(h2.m.empty());
    CHECK(!h2.listen_port);
    CHECK(!h2.reqq);
    CHECK(!h2.metadata_size);
    CHECK(!h2.your_ip);
    // Very long client names are truncated; invalid UTF-8 sanitised.
    std::string longv = "d1:v300:" + std::string(300, 'x') + "e";
    ExtendedHandshake h3;
    REQUIRE(!parse_extended_handshake(as_bytes(longv), h3));
    CHECK_EQ(h3.client.size(), size_t{128});
    ExtendedHandshake h4;
    REQUIRE(!parse_extended_handshake(as_bytes(std::string_view("d1:v2:\xff\xfe" "e", 9)), h4));
    CHECK(h4.client.find('\xff') == std::string::npos);

    ExtendedHandshake h5;
    CHECK(parse_extended_handshake(as_bytes("li1ee"), h5) == Errc::protocol_error);
    CHECK(parse_extended_handshake(as_bytes("d1:m"), h5) == Errc::protocol_error);
    CHECK(parse_extended_handshake({}, h5) == Errc::protocol_error);
    // Nesting bomb
    std::string deep(500, 'l');
    CHECK(parse_extended_handshake(as_bytes(deep), h5) == Errc::protocol_error);
}

TEST(wire_ut_metadata_roundtrip_and_validation) {
    Bytes wire;
    encode_metadata_request(wire, 9, 3);
    auto [id, payload] = reparse(wire);
    CHECK_EQ(id, 9);
    MetadataMessage m;
    REQUIRE(!parse_metadata_message(payload, m));
    CHECK(m.type == MetadataMsgType::request);
    CHECK_EQ(m.piece, 3u);

    wire.clear();
    encode_metadata_reject(wire, 9, 4);
    auto [id2, p2] = reparse(wire);
    REQUIRE(!parse_metadata_message(p2, m));
    CHECK(m.type == MetadataMsgType::reject);
    CHECK_EQ(m.piece, 4u);

    // total 40000 bytes -> pieces of 16384, 16384, 7232
    CHECK_EQ(metadata_num_pieces(40000), 3u);
    CHECK_EQ(metadata_num_pieces(16384), 1u);
    Bytes data(16384, 0x61);
    wire.clear();
    encode_metadata_data(wire, 9, 1, 40000, data);
    auto [id3, p3] = reparse(wire);
    REQUIRE(!parse_metadata_message(p3, m));
    CHECK(m.type == MetadataMsgType::data);
    CHECK_EQ(m.piece, 1u);
    CHECK_EQ(m.total_size, u64{40000});
    CHECK_EQ(m.data.size(), size_t{16384});
    CHECK_EQ(m.data[0], 0x61);

    Bytes last(7232, 0x62);
    wire.clear();
    encode_metadata_data(wire, 9, 2, 40000, last);
    auto [id4, p4] = reparse(wire);
    REQUIRE(!parse_metadata_message(p4, m));
    CHECK_EQ(m.data.size(), size_t{7232});

    // Wrong size for the last piece, piece beyond total, oversize, missing fields.
    wire.clear();
    encode_metadata_data(wire, 9, 2, 40000, data);
    auto [i5, p5] = reparse(wire);
    CHECK(parse_metadata_message(p5, m) == Errc::protocol_error);
    wire.clear();
    encode_metadata_data(wire, 9, 3, 40000, last);
    auto [i6, p6] = reparse(wire);
    CHECK(parse_metadata_message(p6, m) == Errc::protocol_error);
    Bytes huge(16385, 1);
    wire.clear();
    encode_metadata_data(wire, 9, 0, 40000, huge);
    auto [i7, p7] = reparse(wire);
    CHECK(parse_metadata_message(p7, m) == Errc::protocol_error);
    CHECK(parse_metadata_message(as_bytes("d8:msg_typei0ee"), m) == Errc::protocol_error);
    CHECK(parse_metadata_message(as_bytes("d8:msg_typei0e5:piecei-1ee"), m) == Errc::protocol_error);
    CHECK(parse_metadata_message(as_bytes("d8:msg_typei1e5:piecei0ee"), m) == Errc::protocol_error);
    CHECK(parse_metadata_message(as_bytes("d8:msg_typei1e5:piecei0e10:total_sizei0ee"), m) == Errc::protocol_error);
    CHECK(parse_metadata_message(as_bytes("d8:msg_typei7e5:piecei0ee"), m) == Errc::unsupported);
    CHECK(parse_metadata_message(as_bytes("garbage"), m) == Errc::protocol_error);
}

TEST(wire_ut_pex_roundtrip_and_limits) {
    PexMessage msg;
    msg.added.push_back({Endpoint(IpAddress::v4(1, 2, 3, 4), 6881), u8(pex_flags::seed | pex_flags::utp)});
    msg.added.push_back({Endpoint(IpAddress::v4(5, 6, 7, 8), 51413), pex_flags::prefers_encryption});
    msg.added.push_back({Endpoint(*IpAddress::parse("2001:db8::1"), 1234),
                         u8(pex_flags::holepunch | pex_flags::reachable)});
    msg.dropped.push_back(Endpoint(IpAddress::v4(9, 9, 9, 9), 9999));
    msg.dropped.push_back(Endpoint(*IpAddress::parse("2001:db8::2"), 4321));
    Bytes wire;
    encode_pex(wire, ext::ut_pex, msg);
    auto [id, payload] = reparse(wire);
    CHECK_EQ(id, ext::ut_pex);
    PexMessage got;
    REQUIRE(!parse_pex(payload, got));
    REQUIRE(got.added.size() == 3);
    CHECK(got.added[0] == msg.added[0]);
    CHECK(got.added[1] == msg.added[1]);
    CHECK(got.added[2] == msg.added[2]);
    REQUIRE(got.dropped.size() == 2);
    CHECK(got.dropped[0] == msg.dropped[0]);
    CHECK(got.dropped[1] == msg.dropped[1]);

    // Junk entries (port 0, 0.0.0.0, multicast, broadcast) are dropped; missing
    // flags default to 0.
    std::string added;
    Endpoint(IpAddress::v4(1, 1, 1, 1), 0).append_compact(added);
    Endpoint(IpAddress::v4(0, 0, 0, 0), 80).append_compact(added);
    Endpoint(IpAddress::v4(224, 0, 0, 1), 80).append_compact(added);
    Endpoint(IpAddress::v4(255, 255, 255, 255), 80).append_compact(added);
    Endpoint(IpAddress::v4(10, 0, 0, 1), 80).append_compact(added);
    BValue d = BValue::make_dict();
    d.set("added", BValue(added));
    d.set("added.f", BValue(std::string("\x01", 1)));
    std::string enc = bencode(d);
    REQUIRE(!parse_pex(as_bytes(enc), got));
    REQUIRE(got.added.size() == 1);
    CHECK(got.added[0].endpoint == Endpoint(IpAddress::v4(10, 0, 0, 1), 80));
    CHECK_EQ(got.added[0].flags, 0);

    // Limits.
    std::string many;
    for (int i = 0; i < 201; ++i) Endpoint(IpAddress::v4(10, 0, u8(i / 250), u8(1 + i % 250)), 80).append_compact(many);
    BValue d2 = BValue::make_dict();
    d2.set("added", BValue(many));
    std::string enc2 = bencode(d2);
    CHECK(parse_pex(as_bytes(enc2), got) == Errc::protocol_error);
    PexLimits lim;
    lim.max_added = 300;
    CHECK(!parse_pex(as_bytes(enc2), got, lim));
    CHECK_EQ(got.added.size(), size_t{201});
    lim.max_added = 50;  // a stricter engine setting
    std::string fifty_one;
    for (int i = 0; i < 51; ++i) Endpoint(IpAddress::v4(10, 1, 0, u8(1 + i)), 80).append_compact(fifty_one);
    BValue d51 = BValue::make_dict();
    d51.set("added6", BValue(std::string()));
    d51.set("added", BValue(fifty_one));
    CHECK(parse_pex(as_bytes(bencode(d51)), got, lim) == Errc::protocol_error);
    BValue d3 = BValue::make_dict();
    d3.set("dropped", BValue(many));
    std::string enc3 = bencode(d3);
    CHECK(parse_pex(as_bytes(enc3), got) == Errc::protocol_error);
    // Bad lengths / not a dict.
    BValue d4 = BValue::make_dict();
    d4.set("added", BValue(std::string(7, 'x')));
    CHECK(parse_pex(as_bytes(bencode(d4)), got) == Errc::protocol_error);
    BValue d5 = BValue::make_dict();
    d5.set("added6", BValue(std::string(17, 'x')));
    CHECK(parse_pex(as_bytes(bencode(d5)), got) == Errc::protocol_error);
    CHECK(parse_pex(as_bytes("i5e"), got) == Errc::protocol_error);
    // Empty message is fine.
    PexMessage empty;
    wire.clear();
    encode_pex(wire, 1, empty);
    auto [i9, p9] = reparse(wire);
    CHECK(!parse_pex(p9, got));
    CHECK(got.added.empty() && got.dropped.empty());
}

TEST(wire_ut_holepunch_roundtrip) {
    for (HolepunchType t : {HolepunchType::rendezvous, HolepunchType::connect, HolepunchType::error}) {
        for (bool v6 : {false, true}) {
            HolepunchMessage m;
            m.type = t;
            m.endpoint = v6 ? Endpoint(*IpAddress::parse("2001:db8::7"), 4000) : Endpoint(IpAddress::v4(1, 2, 3, 4), 5000);
            m.error = t == HolepunchType::error ? HolepunchError::not_connected : HolepunchError::none;
            Bytes wire;
            encode_holepunch(wire, ext::ut_holepunch, m);
            auto [id, payload] = reparse(wire);
            CHECK_EQ(id, ext::ut_holepunch);
            CHECK_EQ(payload.size(), size_t{v6 ? 24u : 12u});
            HolepunchMessage got;
            REQUIRE(!parse_holepunch(payload, got));
            CHECK(got.type == m.type);
            CHECK(got.endpoint == m.endpoint);
            CHECK(got.error == m.error);
        }
    }
    CHECK(std::string(holepunch_error_name(HolepunchError::no_self)).size() > 0);
    HolepunchMessage got;
    u8 short_msg[5] = {0, 0, 1, 2, 3};
    CHECK(parse_holepunch(short_msg, got) == Errc::protocol_error);
    u8 bad_addr[12] = {0, 7, 1, 2, 3, 4, 0, 80, 0, 0, 0, 0};
    CHECK(parse_holepunch(bad_addr, got) == Errc::protocol_error);
    u8 bad_type[12] = {9, 0, 1, 2, 3, 4, 0, 80, 0, 0, 0, 0};
    CHECK(parse_holepunch(bad_type, got) == Errc::unsupported);
    u8 v6_trunc[14] = {1, 1, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12};
    CHECK(parse_holepunch(v6_trunc, got) == Errc::protocol_error);
}

TEST(wire_donthave_and_upload_only) {
    Bytes wire;
    encode_donthave(wire, ext::lt_donthave, 77);
    auto [id, payload] = reparse(wire);
    CHECK_EQ(id, ext::lt_donthave);
    u32 piece = 0;
    REQUIRE(!parse_donthave(payload, piece));
    CHECK_EQ(piece, 77u);
    u8 three[3] = {};
    CHECK(parse_donthave(three, piece) == Errc::protocol_error);

    wire.clear();
    encode_upload_only(wire, ext::upload_only, true);
    auto [id2, p2] = reparse(wire);
    bool uo = false;
    REQUIRE(!parse_upload_only(p2, uo));
    CHECK(uo);
    CHECK(parse_upload_only({}, uo) == Errc::protocol_error);
}

TEST(wire_client_names) {
    struct Case {
        const char* id;
        const char* name;
    };
    const Case cases[] = {
        {"-qB4650-xxxxxxxxxxxx", "qBittorrent 4.6.5"},
        {"-qB4610-xxxxxxxxxxxx", "qBittorrent 4.6.1"},
        {"-MN0100-xxxxxxxxxxxx", "Monsoon 0.1.0"},
        {"-TR2940-xxxxxxxxxxxx", "Transmission 2.94"},
        {"-TR3000-xxxxxxxxxxxx", "Transmission 3.00"},
        {"-TR4050-xxxxxxxxxxxx", "Transmission 4.0.5"},
        {"-TR400B-xxxxxxxxxxxx", "Transmission 4.0.0 (Beta)"},
        {"-TR0072-xxxxxxxxxxxx", "Transmission 0.72"},
        {"-TR111Z-xxxxxxxxxxxx", "Transmission 1.11+"},
        {"-LT2090-xxxxxxxxxxxx", "libtorrent 2.0.9"},
        {"-LT1220-xxxxxxxxxxxx", "libtorrent 1.2.2"},
        {"-lt0D60-xxxxxxxxxxxx", "rTorrent 0.13.6"},
        {"-DE13F0-xxxxxxxxxxxx", "Deluge 1.3.15"},
        {"-DE2110-xxxxxxxxxxxx", "Deluge 2.1.1"},
        {"-UT3550-xxxxxxxxxxxx", "\xC2\xB5Torrent 3.5.5"},
        {"-UT341B-xxxxxxxxxxxx", "\xC2\xB5Torrent 3.4.1 Beta"},
        {"-UM1830-xxxxxxxxxxxx", "\xC2\xB5Torrent Mac 1.8.3"},
        {"-BT7a5W-xxxxxxxxxxxx", "BitTorrent 7.10.5"},
        {"-BI3600-xxxxxxxxxxxx", "BiglyBT 3.6.0"},
        {"-AZ5770-xxxxxxxxxxxx", "Vuze 5.7.7"},
        {"-AZ2504-xxxxxxxxxxxx", "Azureus 2.5.0.4"},
        {"-BC0170-xxxxxxxxxxxx", "BitComet 1.70"},
        {"-KT5100-xxxxxxxxxxxx", "KTorrent 5.1.0"},
        {"-WW0109-xxxxxxxxxxxx", "WebTorrent 1.9"},
        {"-WD0011-xxxxxxxxxxxx", "WebTorrent Desktop 0.11"},
        {"-PI0400-xxxxxxxxxxxx", "PicoTorrent 0.4.0"},
        {"-FD6100-xxxxxxxxxxxx", "Free Download Manager 6.1.0"},
        {"TIX0291-xxxxxxxxxxxx", "Tixati 2.91"},
        {"M7-4-0--xxxxxxxxxxxx", "Mainline 7.4.0"},
        {"M4-20-8-xxxxxxxxxxxx", "Mainline 4.20.8"},
        {"Q1-10-0-xxxxxxxxxxxx", "Queen Bee 1.10.0"},
        {"T03I-----xxxxxxxxxxx", "BitTornado 0.3.18"},
        {"S58B-----xxxxxxxxxxx", "Shadow 5.8.11"},
        {"A2-1-36-0-xxxxxxxxxx", "aria2 1.36.0"},
        {"XBT054d-xxxxxxxxxxxx", "XBT Client 0.5.4 (debug)"},
        {"OP7685xxxxxxxxxxxxxx", "Opera (build 7685)"},
        {"-ML2.7.2-xxxxxxxxxxx", "MLdonkey 2.7.2"},
        {"-UT3612B-xxxxxxxxxxx", "\xC2\xB5Torrent 3.6.12 Beta"},
        {"-ZZ1234-xxxxxxxxxxxx", "Unknown (-ZZ1234-)"},
        {"-qB----xxxxxxxxxxxxx", "Unknown (-qB----x)"},
    };
    for (const Case& c : cases) {
        std::string got = client_name(id_of(c.id));
        if (got != c.name) mn::test::report_failure(__FILE__, __LINE__, std::string(c.id) + " -> '" + got + "', expected '" + c.name + "'");
    }
    // exbc (old BitComet / BitLord) with binary version bytes.
    Hash20 bc = id_of("exbc\x01\x10" "LORDxxxxxxxxxx");
    CHECK_EQ(client_name(bc), std::string("BitLord 1.16"));
    Hash20 bc2 = id_of("exbc\x00\x38xxxxxxxxxxxxxx");
    bc2.bytes[4] = 0;
    bc2.bytes[5] = 0x38;
    CHECK_EQ(client_name(bc2), std::string("BitComet 0.56"));
    // Binary junk -> hex of the first 8 bytes.
    Hash20 junk;
    for (int i = 0; i < 20; ++i) junk.bytes[i] = static_cast<u8>(i * 13 + 1);
    CHECK_EQ(client_name(junk), std::string("Unknown (010e1b2835424f5c)"));
    // Short input is tolerated.
    CHECK_EQ(client_name(as_bytes("-qB4650-")), std::string("qBittorrent 4.6.5"));
}

TEST(wire_generate_peer_id) {
    Hash20 a = generate_peer_id();
    Hash20 b = generate_peer_id();
    CHECK(std::memcmp(a.bytes.data(), "-MN0100-", 8) == 0);
    CHECK(a != b);
    for (u8 c : a.bytes) CHECK((c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '-');
    CHECK_EQ(client_name(a), std::string("Monsoon 0.1.0"));
    // Character distribution sanity: many ids cover the alphabet.
    std::set<u8> seen;
    for (int i = 0; i < 200; ++i) {
        Hash20 x = generate_peer_id("-MN0100-");
        for (size_t k = 8; k < 20; ++k) seen.insert(x.bytes[k]);
    }
    CHECK(seen.size() > 55);
    Hash20 longp = generate_peer_id("0123456789abcdefghijXYZ");
    CHECK(std::memcmp(longp.bytes.data(), "0123456789abcdefghij", 20) == 0);
}
