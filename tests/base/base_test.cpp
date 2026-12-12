#include "base/bencode.hpp"
#include "base/bitfield.hpp"
#include "base/encoding.hpp"
#include "base/endpoint.hpp"
#include "base/json.hpp"
#include "base/strings.hpp"
#include "base/test.hpp"
#include "base/url.hpp"

using namespace mn;

TEST(bencode_roundtrip) {
    std::string in = "d3:bar4:spam3:fooi42e4:listli-3e0:lee1:xdee";
    BValue v;
    std::string err;
    REQUIRE(bdecode(as_bytes(in), v, &err));
    CHECK_EQ(*v.get_string("bar"), std::string("spam"));
    CHECK_EQ(*v.get_int("foo"), i64(42));
    CHECK_EQ(v.get_list("list")->size(), size_t(3));
    CHECK_EQ(bencode(v), in);
}

TEST(bencode_rejects_malformed) {
    BValue v;
    for (const char* bad : {"i01e", "i-0e", "ie", "5:abc", "d1:ai1e", "l", "x", "i1ei2e", "d i1e e"}) {
        CHECK(!bdecode(as_bytes(bad), v));
    }
}

TEST(bencode_raw_span_and_sorting) {
    std::string in = "d4:infod4:name1:ae1:ai1ee";  // unsorted keys
    BValue v;
    REQUIRE(bdecode(as_bytes(in), v));
    const BValue* info = v.find("info");
    REQUIRE(info);
    CHECK_EQ(in.substr(info->raw_begin, info->raw_end - info->raw_begin), std::string("d4:name1:ae"));
    CHECK_EQ(bencode(v), std::string("d1:ai1e4:infod4:name1:aee"));
}

TEST(endpoint_parse_format) {
    auto a = IpAddress::parse("2001:db8::1");
    REQUIRE(a);
    CHECK_EQ(a->to_string(), std::string("2001:db8::1"));
    CHECK_EQ(IpAddress::parse("::")->to_string(), std::string("::"));
    CHECK_EQ(IpAddress::parse("fe80::1:2:3")->to_string(), std::string("fe80::1:2:3"));
    CHECK_EQ(IpAddress::parse("1:2:3:4:5:6:7:8")->to_string(), std::string("1:2:3:4:5:6:7:8"));
    CHECK_EQ(IpAddress::parse("::ffff:1.2.3.4")->unmapped().to_string(), std::string("1.2.3.4"));
    CHECK(!IpAddress::parse("1.2.3"));
    CHECK(!IpAddress::parse("1.2.3.256"));
    CHECK(!IpAddress::parse("1::2::3"));
    auto e = Endpoint::parse("[::1]:6881");
    REQUIRE(e);
    CHECK_EQ(e->port, u16(6881));
    CHECK(e->addr.is_loopback());
    CHECK_EQ(Endpoint::parse("10.0.0.1:80")->to_string(), std::string("10.0.0.1:80"));
    CHECK(IpAddress::parse("10.1.2.3")->is_private());
    CHECK(IpAddress::parse("8.8.8.8")->is_global());
    CHECK(!IpAddress::parse("192.168.1.1")->is_global());
    std::string compact;
    Endpoint(IpAddress::v4(1, 2, 3, 4), 0x1AE1).append_compact(compact);
    auto list = Endpoint::parse_compact_list(as_bytes(compact), IpAddress::Family::v4);
    REQUIRE(list.size() == 1);
    CHECK_EQ(list[0].to_string(), std::string("1.2.3.4:6881"));
}

TEST(encodings) {
    CHECK_EQ(base32_encode(as_bytes("foobar")), std::string("MZXW6YTBOI"));
    CHECK_EQ(to_string(*base32_decode("mzxw6ytboi======")), std::string("foobar"));
    CHECK_EQ(base64_encode(as_bytes("foob")), std::string("Zm9vYg=="));
    CHECK_EQ(to_string(*base64_decode("Zm9vYmFy")), std::string("foobar"));
    CHECK_EQ(url_encode(std::string_view("a b/\x01")), std::string("a%20b%2F%01"));
    CHECK_EQ(url_decode("a%20b+c", true), std::string("a b c"));
    CHECK(utf8_valid("h\xC3\xA9llo"));
    CHECK(!utf8_valid("bad\xC3"));
    CHECK_EQ(utf8_sanitize("ok\xFF"), std::string("ok\xEF\xBF\xBD"));
}

TEST(url_parse) {
    auto u = Url::parse("udp://tracker.example.org:1337/announce");
    REQUIRE(u);
    CHECK_EQ(u->scheme, std::string("udp"));
    CHECK_EQ(u->host, std::string("tracker.example.org"));
    CHECK_EQ(u->port, u16(1337));
    auto h = Url::parse("https://[2001:db8::1]/a/b?x=1#f");
    REQUIRE(h);
    CHECK_EQ(h->host, std::string("2001:db8::1"));
    CHECK_EQ(h->port, u16(443));
    CHECK_EQ(h->target(), std::string("/a/b?x=1"));
    auto r1 = h->resolve("../c");
    REQUIRE(r1);
    CHECK_EQ(r1->path, std::string("/a/../c"));
    auto r2 = h->resolve("/z?q");
    REQUIRE(r2);
    CHECK_EQ(r2->target(), std::string("/z?q"));
}

TEST(bitfield_ops) {
    Bitfield b(10);
    b.set(0);
    b.set(9);
    CHECK_EQ(b.count(), size_t(2));
    CHECK_EQ(b.to_bytes()[0], u8(0x80));
    CHECK_EQ(b.to_bytes()[1], u8(0x40));
    Bitfield all(10, true);
    CHECK(all.all());
    CHECK_EQ(all.to_bytes()[1], u8(0xC0));
    CHECK_EQ(b.count_missing_from(all), size_t(8));
    auto c = Bitfield::from_bytes(all.span(), 10);
    CHECK(c == all);
}

TEST(json_roundtrip) {
    auto j = Json::parse(R"({"a": 1, "b": [true, null, "xé\n"], "c": {"d": -2.5e1}})");
    REQUIRE(j);
    CHECK_EQ(j->get_int("a", 0), i64(1));
    CHECK_EQ(j->find("c")->get_number("d", 0), -25.0);
    auto again = Json::parse(j->dump());
    REQUIRE(again);
    CHECK_EQ(again->dump(-1), j->dump(-1));
    CHECK(!Json::parse("{\"a\":}"));
    CHECK(!Json::parse("[1,]"));
}

TEST(formatting) {
    CHECK_EQ(format_bytes(0), std::string("0 B"));
    CHECK_EQ(format_bytes(1536), std::string("1.50 KB"));
    CHECK_EQ(format_rate(2.5 * 1024 * 1024), std::string("2.5 MB/s"));
    CHECK_EQ(format_duration(3725), std::string("1h 02m"));
    CHECK_EQ(format_percent(0.999999, false), std::string("99.9%"));
}
