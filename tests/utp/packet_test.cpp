#include "base/test.hpp"
#include "utp/delay.hpp"
#include "utp/packet.hpp"
#include "utp/utp.hpp"

using namespace mn;
using namespace mn::utp;

TEST(utp_seq_arithmetic) {
    CHECK(seq_less(1, 2));
    CHECK(!seq_less(2, 1));
    CHECK(seq_less(65535, 0));
    CHECK(seq_less(65000, 100));
    CHECK(!seq_less(100, 65000));
    CHECK(seq_greater(0, 65535));
    CHECK(seq_less_eq(7, 7));
    CHECK_EQ(seq_dist(65534, 2), u16{4});
    CHECK_EQ(seq_dist(5, 5), u16{0});
    CHECK(wrap_less32(0xFFFFFFF0u, 5));
    CHECK(!wrap_less32(5, 0xFFFFFFF0u));
}

TEST(utp_packet_roundtrip) {
    Header h;
    h.type = PacketType::data;
    h.conn_id = 0xBEEF;
    h.timestamp_us = 0x01020304;
    h.timestamp_diff_us = 0xA0B0C0D0;
    h.wnd_size = 1 << 20;
    h.seq_nr = 65535;
    h.ack_nr = 17;
    const u8 sack[4] = {0x05, 0x00, 0x80, 0x01};
    const Bytes payload = to_bytes("hello uTP");
    Bytes out;
    build_packet(out, h, sack, 0, payload);
    CHECK_EQ(out.size(), kHeaderSize + 2 + 4 + payload.size());
    CHECK_EQ(out[0], u8{0x01});  // ST_DATA, version 1
    CHECK_EQ(out[1], kExtSack);

    Packet p;
    REQUIRE(parse_packet(out, p));
    CHECK(p.h.type == PacketType::data);
    CHECK_EQ(p.h.conn_id, u16{0xBEEF});
    CHECK_EQ(p.h.timestamp_us, u32{0x01020304});
    CHECK_EQ(p.h.timestamp_diff_us, u32{0xA0B0C0D0});
    CHECK_EQ(p.h.wnd_size, u32{1 << 20});
    CHECK_EQ(p.h.seq_nr, u16{65535});
    CHECK_EQ(p.h.ack_nr, u16{17});
    REQUIRE(p.sack.size() == 4);
    CHECK_EQ(p.sack[2], u8{0x80});
    CHECK_EQ(to_string(p.payload), std::string("hello uTP"));
}

TEST(utp_packet_padding_exact_sizes) {
    // MTU probes are padded with ignorable extensions to an exact size.
    Header h;
    h.type = PacketType::data;
    const Bytes payload(500, 0x42);
    const u8 sack[8] = {1, 0, 0, 0, 0, 0, 0, 0};
    for (size_t pad : {size_t{2}, size_t{3}, size_t{5}, size_t{10}, size_t{11}, size_t{12}, size_t{200},
                       size_t{257}, size_t{258}, size_t{259}, size_t{267}, size_t{514}, size_t{900}, size_t{1000}}) {
        for (size_t sl : {size_t{0}, size_t{8}}) {
            Bytes out;
            build_packet(out, h, ByteSpan(sack, sl), pad, payload);
            CHECK_EQ(out.size(), kHeaderSize + extension_overhead(sl, pad) + payload.size());
            // Exact size, except for tiny paddings that cannot be expressed.
            if (sl || pad >= 12 || pad == 10) CHECK_EQ(out.size(), kHeaderSize + (sl ? sl + 2 : 0) + pad + 500);
            // libutp rejects packets whose first extension type is >= 3.
            CHECK(out[1] < 3);
            Packet p;
            REQUIRE(parse_packet(out, p));
            CHECK_EQ(p.payload.size(), payload.size());
            CHECK_EQ(p.sack.size(), sl);
            CHECK(p.payload[0] == 0x42 && p.payload[499] == 0x42);
        }
    }
}

TEST(utp_packet_rejects_malformed) {
    Packet p;
    Bytes b(19, 0);
    b[0] = 0x41;
    CHECK(!parse_packet(b, p));  // short
    b.assign(20, 0);
    b[0] = 0x42;                 // version 2
    CHECK(!parse_packet(b, p));
    b[0] = 0x51;                 // type 5
    CHECK(!parse_packet(b, p));
    b[0] = 0x21;                 // ST_STATE v1
    CHECK(parse_packet(b, p));
    b[1] = kExtSack;             // extension announced but missing
    CHECK(!parse_packet(b, p));
    b.push_back(0);
    b.push_back(8);              // claims 8 bytes, has 2
    b.push_back(1);
    b.push_back(2);
    CHECK(!parse_packet(b, p));
    b.resize(22 + 8, 0xFF);
    CHECK(parse_packet(b, p));
    CHECK_EQ(p.sack.size(), size_t{8});
    // Unknown extensions are skipped.
    b[1] = 0x77;
    CHECK(parse_packet(b, p));
    CHECK(p.sack.empty());
    // DHT and UDP-tracker traffic never looks like uTP.
    CHECK(!Context::looks_like_utp(as_bytes("d1:ad2:id20:abcdefghij0123456789e1:q4:ping1:t2:aa1:y1:qe")));
    Bytes tracker(16, 0);
    tracker[3] = 1;
    CHECK(!Context::looks_like_utp(tracker));
}

TEST(utp_delay_history) {
    DelayHistory d;
    d.configure(120s);
    TimePoint t{};
    t += 1000s;
    CHECK(!d.valid());
    // Clock offset near the 32-bit wrap: base ~ 0xFFFFFF00.
    const u32 off = 0xFFFFFF00u;
    d.add(off + 50'000, t);
    d.add(off + 30'000, t + 1s);
    d.add(off + 90'000, t + 2s);
    CHECK(d.valid());
    CHECK_EQ(d.base(), off + 30'000);
    d.add(off + 80'000, t + 3s);
    d.add(off + 70'000, t + 4s);
    CHECK_EQ(d.queuing(), u32{40'000});  // min of last 3 (70ms) minus base (30ms)
    // The 30 ms minimum ages out after the window.
    for (int i = 0; i < 9; ++i) d.add(off + 60'000, t + 20s * (i + 1) + 5s);
    CHECK_EQ(d.base(), off + 60'000);
    // Drift compensation moves the base.
    d.shift(5'000);
    CHECK_EQ(d.base(), off + 65'000);
    // A clock jump of more than 20 s restarts the history.
    d.add(off + 60'000'000, t + 300s);
    CHECK_EQ(d.base(), off + 60'000'000);
    CHECK_EQ(d.queuing(), u32{0});
}
