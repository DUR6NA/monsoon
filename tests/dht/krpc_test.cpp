// KRPC encoding/decoding against the BEP 5 examples and the BEP 32/33/42/43 extensions.
#include <string>

#include "base/test.hpp"
#include "dht/krpc.hpp"

using namespace mn;
using namespace mn::dht;

namespace {

NodeId id20(std::string_view s) { return NodeId::from_span(as_bytes(s)); }

Message must_parse(std::string_view s) {
    Message m;
    std::string why;
    if (!parse_message(as_bytes(s), m, &why)) {
        ::mn::test::report_failure(__FILE__, __LINE__, "parse failed: " + why + " for " + std::string(s));
        throw ::mn::test::RequireFailed{};
    }
    return m;
}

bool parses(std::string_view s) {
    Message m;
    return parse_message(as_bytes(s), m);
}

}  // namespace

TEST(krpc_bep5_ping) {
    const std::string q = "d1:ad2:id20:abcdefghij0123456789e1:q4:ping1:t2:aa1:y1:qe";
    Message m = must_parse(q);
    CHECK(m.type == MessageType::query);
    CHECK(m.method == Method::ping);
    CHECK_EQ(m.tid, std::string("aa"));
    CHECK(m.has_id);
    CHECK(m.id == id20("abcdefghij0123456789"));
    CHECK_EQ(encode_message(m), q);

    const std::string r = "d1:rd2:id20:mnopqrstuvwxyz123456e1:t2:aa1:y1:re";
    m = must_parse(r);
    CHECK(m.type == MessageType::response);
    CHECK(m.id == id20("mnopqrstuvwxyz123456"));
    CHECK(!m.nodes_present && !m.values_present);
    CHECK_EQ(encode_message(m), r);
}

TEST(krpc_bep5_find_node) {
    const std::string q =
        "d1:ad2:id20:abcdefghij01234567896:target20:mnopqrstuvwxyz123456e1:q9:find_node1:t2:aa1:y1:qe";
    Message m = must_parse(q);
    CHECK(m.method == Method::find_node);
    CHECK(m.has_target);
    CHECK(m.target == id20("mnopqrstuvwxyz123456"));
    CHECK(!m.want_v4 && !m.want_v6);
    CHECK_EQ(encode_message(m), q);

    // The BEP's response example abbreviates "nodes" to 9 bytes: no complete entry.
    m = must_parse("d1:rd2:id20:0123456789abcdefghij5:nodes9:def456...e1:t2:aa1:y1:re");
    CHECK(m.nodes_present);
    CHECK(m.nodes.empty());
    CHECK(m.id == id20("0123456789abcdefghij"));
}

TEST(krpc_bep5_get_peers) {
    const std::string q =
        "d1:ad2:id20:abcdefghij01234567899:info_hash20:mnopqrstuvwxyz123456e1:q9:get_peers1:t2:aa1:y1:qe";
    Message m = must_parse(q);
    CHECK(m.method == Method::get_peers);
    CHECK(m.target == id20("mnopqrstuvwxyz123456"));
    CHECK_EQ(encode_message(m), q);

    const std::string values =
        "d1:rd2:id20:abcdefghij01234567895:token8:aoeusnth6:valuesl6:axje.u6:idhtnmee1:t2:aa1:y1:re";
    m = must_parse(values);
    CHECK_EQ(m.token, std::string("aoeusnth"));
    REQUIRE(m.values.size() == 2);
    CHECK_EQ(m.values[0].to_string(), std::string("97.120.106.101:11893"));
    CHECK_EQ(m.values[1].to_string(), std::string("105.100.104.116:28269"));
    CHECK_EQ(encode_message(m), values);

    m = must_parse("d1:rd2:id20:abcdefghij01234567895:nodes9:def456...5:token8:aoeusnthe1:t2:aa1:y1:re");
    CHECK(m.nodes_present);
    CHECK_EQ(m.token, std::string("aoeusnth"));
}

TEST(krpc_bep5_announce_peer) {
    const std::string q =
        "d1:ad2:id20:abcdefghij012345678912:implied_porti1e9:info_hash20:mnopqrstuvwxyz1234564:porti6881e5:token8:"
        "aoeusnthe1:q13:announce_peer1:t2:aa1:y1:qe";
    Message m = must_parse(q);
    CHECK(m.method == Method::announce_peer);
    CHECK(m.implied_port);
    CHECK(m.has_port);
    CHECK_EQ(m.port, u16{6881});
    CHECK_EQ(m.token, std::string("aoeusnth"));
    CHECK(m.target == id20("mnopqrstuvwxyz123456"));
    CHECK_EQ(encode_message(m), q);
    CHECK_EQ(encode_message(must_parse("d1:rd2:id20:mnopqrstuvwxyz123456e1:t2:aa1:y1:re")),
             std::string("d1:rd2:id20:mnopqrstuvwxyz123456e1:t2:aa1:y1:re"));
}

TEST(krpc_bep5_errors) {
    const std::string e = "d1:eli201e23:A Generic Error Ocurrede1:t2:aa1:y1:ee";
    Message m = must_parse(e);
    CHECK(m.type == MessageType::error);
    CHECK_EQ(m.error_code, errcode::generic);
    CHECK_EQ(m.error_message, std::string("A Generic Error Ocurred"));
    CHECK_EQ(encode_message(m), e);

    Message out;
    out.type = MessageType::error;
    out.tid = "xy";
    out.error_code = errcode::method_unknown;
    out.error_message = "Method Unknown";
    CHECK_EQ(encode_message(out), std::string("d1:eli204e14:Method Unknowne1:t2:xy1:y1:ee"));
    out.error_code = errcode::protocol;
    out.error_message = "bad token";
    m = must_parse(encode_message(out));
    CHECK_EQ(m.error_code, 203);
    CHECK_EQ(m.error_message, std::string("bad token"));

    // Tolerated variants: message only, reversed order, no "e" at all.
    m = must_parse("d1:el11:hello therei202ee1:t1:x1:y1:ee");
    CHECK_EQ(m.error_code, 202);
    CHECK_EQ(m.error_message, std::string("hello there"));
    m = must_parse("d1:t1:x1:y1:ee");
    CHECK_EQ(m.error_code, 0);
}

TEST(krpc_bep32_ipv6_nodes_and_want) {
    Message q = must_parse(
        "d1:ad2:id20:abcdefghij01234567896:target20:mnopqrstuvwxyz1234564:wantl2:n42:n6ee1:q9:find_node1:t2:aa1:y1:"
        "qe");
    CHECK(q.want_v4);
    CHECK(q.want_v6);
    CHECK_EQ(encode_message(q).find("4:wantl2:n42:n6e") != std::string::npos, true);

    Message r;
    r.type = MessageType::response;
    r.tid = "zz";
    r.has_id = true;
    r.id = id20("0123456789abcdefghij");
    r.nodes.push_back(NodeInfo{id20("AAAAAAAAAAAAAAAAAAAA"), *Endpoint::parse("1.2.3.4:6881")});
    r.nodes6.push_back(NodeInfo{id20("BBBBBBBBBBBBBBBBBBBB"), *Endpoint::parse("[2001:db8::1]:6882")});
    r.nodes6.push_back(NodeInfo{id20("CCCCCCCCCCCCCCCCCCCC"), *Endpoint::parse("[2001:db8::2]:1")});
    r.values.push_back(*Endpoint::parse("[2001:db8::99]:51413"));
    r.values.push_back(*Endpoint::parse("5.6.7.8:80"));
    const std::string wire = encode_message(r);
    CHECK(wire.find("5:nodes26:") != std::string::npos);
    CHECK(wire.find("6:nodes676:") != std::string::npos);
    Message back = must_parse(wire);
    CHECK(back.nodes == r.nodes);
    CHECK(back.nodes6 == r.nodes6);
    CHECK(back.values == r.values);
    CHECK_EQ(encode_message(back), wire);
}

TEST(krpc_bep42_ip_field) {
    Message r;
    r.type = MessageType::response;
    r.tid = "t1";
    r.has_id = true;
    r.id = id20("abcdefghij0123456789");
    r.ip = *Endpoint::parse("124.31.75.21:6881");
    const std::string wire = encode_message(r);
    CHECK(wire.find("2:ip6:") != std::string::npos);
    Message back = must_parse(wire);
    REQUIRE(back.ip.has_value());
    CHECK_EQ(back.ip->to_string(), std::string("124.31.75.21:6881"));
    // Wrong-length "ip" is ignored; "ip" inside "r" is accepted too.
    CHECK(!must_parse("d2:ip3:abc1:rd2:id20:abcdefghij0123456789e1:t1:x1:y1:re").ip);
    CHECK(must_parse("d1:rd2:id20:abcdefghij01234567892:ip6:\x7c\x1f\x4b\x15\x1a\xe1"
                     "e1:t1:x1:y1:re")
              .ip.has_value());
}

TEST(krpc_bep33_scrape_fields) {
    Message q;
    q.type = MessageType::query;
    q.method = Method::get_peers;
    q.tid = "sc";
    q.has_id = true;
    q.id = id20("abcdefghij0123456789");
    q.has_target = true;
    q.target = id20("mnopqrstuvwxyz123456");
    q.scrape = true;
    q.noseed = true;
    Message back = must_parse(encode_message(q));
    CHECK(back.scrape);
    CHECK(back.noseed);

    ScrapeBloom bf;
    bf.insert(IpAddress::v4(1, 2, 3, 4));
    Message r;
    r.type = MessageType::response;
    r.tid = "sc";
    r.has_id = true;
    r.id = q.id;
    r.bf_seeds = bf;
    r.bf_peers = ScrapeBloom{};
    back = must_parse(encode_message(r));
    REQUIRE(back.bf_seeds && back.bf_peers);
    CHECK(*back.bf_seeds == bf);
    CHECK(back.bf_peers->empty());
    // A filter of the wrong size is dropped.
    CHECK(!must_parse("d1:rd4:BFsd3:abc2:id20:abcdefghij0123456789e1:t1:x1:y1:re").bf_seeds);

    Message a = must_parse(
        "d1:ad2:id20:abcdefghij01234567899:info_hash20:mnopqrstuvwxyz1234564:porti1e4:seedi1e5:token1:xe1:q13:"
        "announce_peer1:t1:x1:y1:qe");
    CHECK(a.seed);
}

TEST(krpc_bep43_read_only) {
    Message q;
    q.type = MessageType::query;
    q.method = Method::ping;
    q.tid = "ro";
    q.has_id = true;
    q.id = id20("abcdefghij0123456789");
    q.read_only = true;
    const std::string wire = encode_message(q);
    CHECK_EQ(wire, std::string("d1:ad2:id20:abcdefghij0123456789e1:q4:ping2:roi1e1:t2:ro1:y1:qe"));
    CHECK(must_parse(wire).read_only);
}

TEST(krpc_rejects_malformed) {
    CHECK(!parses(""));
    CHECK(!parses("le"));
    CHECK(!parses("i42e"));
    CHECK(!parses("d1:y1:qe"));                                    // no t
    CHECK(!parses("d1:t0:1:y1:qe"));                                // empty t
    CHECK(!parses("d1:t2:aa1:y1:xe"));                              // unknown y
    CHECK(!parses("d1:t2:aa1:y2:qqe"));                             // y not one char
    CHECK(!parses("d1:q4:ping1:t2:aa1:y1:qe"));                     // query without a
    CHECK(!parses("d1:ad2:id20:abcdefghij0123456789e1:t2:aa1:y1:qe"));  // query without q
    CHECK(!parses("d1:t2:aa1:y1:re"));                              // response without r
    CHECK(!parses("d1:rle1:t2:aa1:y1:re"));                         // r not a dict
    CHECK(!parses("d1:ad2:id20:abcdefghij0123456789e1:q4:ping1:t2:aa1:y1:qeXX"));  // trailing data
    CHECK(!parses("d1:ad2:id20:abcdefghij0123456789e1:q4:ping1:t2:aa1:y1:q"));     // truncated
    CHECK(!parses("d1:t33:" + std::string(33, 't') + "1:y1:ee"));  // overlong t
    CHECK(!parses("d1:q33:" + std::string(33, 'q') + "1:ade1:t1:x1:y1:qe"));
    // Too deep.
    std::string deep = "d1:ad1:x" + std::string(15, 'l') + std::string(15, 'e') + "e1:q4:ping1:t1:x1:y1:qe";
    CHECK(!parses(deep));
    // Too big.
    std::string big = "d1:t1:x1:y1:e1:z" + std::to_string(kMaxPacketSize) + ":" + std::string(kMaxPacketSize, 'a') + "e";
    CHECK(!parses(big));
}

TEST(krpc_tolerates_odd_fields) {
    // Short id: parsed, but flagged as missing so the node can answer 203.
    Message m = must_parse("d1:ad2:id3:abce1:q4:ping1:t2:aa1:y1:qe");
    CHECK(!m.has_id);
    // Unknown method keeps its raw name and still finds a target.
    m = must_parse("d1:ad2:id20:abcdefghij01234567896:target20:mnopqrstuvwxyz123456e1:q3:get1:t2:aa1:y1:qe");
    CHECK(m.method == Method::unknown);
    CHECK_EQ(m.method_name, std::string("get"));
    CHECK(m.has_target);
    // Out-of-range port is not a port.
    m = must_parse("d1:ad2:id20:abcdefghij01234567894:porti70000ee1:q13:announce_peer1:t2:aa1:y1:qe");
    CHECK(!m.has_port);
    m = must_parse("d1:ad2:id20:abcdefghij01234567894:porti0ee1:q13:announce_peer1:t2:aa1:y1:qe");
    CHECK(!m.has_port);
    // Values: strings of other lengths and non-strings are skipped.
    m = must_parse("d1:rd2:id20:abcdefghij01234567896:valuesl5:abcdei1e6:axje.uee1:t2:aa1:y1:re");
    REQUIRE(m.values.size() == 1);
    CHECK_EQ(m.values[0].port, u16{11893});
    // A trailing partial node entry is ignored.
    std::string nodes(26 + 10, 'n');
    m = must_parse("d1:rd2:id20:abcdefghij01234567895:nodes36:" + nodes + "e1:t2:aa1:y1:re");
    CHECK_EQ(m.nodes.size(), size_t{1});
    // Version and unknown keys.
    m = must_parse("d1:ad2:id20:abcdefghij0123456789e1:q4:ping1:t2:aa1:v4:LT\x01\x02" "1:y1:q3:zzzi1ee");
    CHECK_EQ(m.version, std::string("LT\x01\x02"));
}

TEST(krpc_compact_node_limits) {
    std::string many;
    for (int i = 0; i < 100; ++i) {
        NodeInfo n;
        n.id.bytes[0] = static_cast<u8>(i);
        n.ep = Endpoint(IpAddress::v4(10, 0, 0, static_cast<u8>(i)), static_cast<u16>(1000 + i));
        append_compact_node(many, n);
    }
    auto parsed = parse_compact_nodes(as_bytes(many), IpAddress::Family::v4, kMaxNodesPerKey);
    CHECK_EQ(parsed.size(), kMaxNodesPerKey);
    CHECK_EQ(parsed[5].ep.port, u16{1005});
    CHECK_EQ(parsed[5].id.bytes[0], u8{5});
}
