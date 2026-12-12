// CRC-32C, BEP 42 node ids, XOR distance helpers.
#include "base/random.hpp"
#include "base/test.hpp"
#include "dht/crc32c.hpp"
#include "dht/node_id.hpp"

using namespace mn;
using namespace mn::dht;

namespace {
NodeId hex_id(std::string_view hex) { return *NodeId::from_hex(hex); }
IpAddress ip(std::string_view s) { return *IpAddress::parse(s); }
}  // namespace

TEST(crc32c_vectors) {
    CHECK_EQ(crc32c(as_bytes("123456789")), u32{0xE3069283});
    CHECK_EQ(crc32c(ByteSpan{}), u32{0});
    const u8 zeros[32] = {};
    CHECK_EQ(crc32c(ByteSpan(zeros, 32)), u32{0x8A9136AA});  // RFC 3720 B.4
    // Incremental use.
    CHECK_EQ(crc32c(as_bytes("6789"), crc32c(as_bytes("12345"))), u32{0xE3069283});
}

TEST(bep42_test_vectors) {
    struct Vec {
        const char* ip;
        u8 rand;
        const char* id;
    };
    // The table from BEP 42.
    const Vec vectors[] = {
        {"124.31.75.21", 1, "5fbfbff10c5d6a4ec8a88e4c6ab4c28b95eee401"},
        {"21.75.31.124", 86, "5a3ce9c14e7a08645677bbd1cfe7d8f956d53256"},
        {"65.23.51.170", 22, "a5d43220bc8f112a3d426c84764f8c2a1150e616"},
        {"84.124.73.14", 65, "1b0321dd1bb1fe518101ceef99462b947a01ff41"},
        {"43.213.53.83", 90, "e56f6cbf5b7c4be0237986d5243b87aa6d51305a"},
    };
    for (const Vec& v : vectors) {
        const NodeId expected = hex_id(v.id);
        // The BEP's ids use the example's own random bits as fill.
        CHECK_EQ(bep42_node_id(ip(v.ip), v.rand, expected).hex(), std::string(v.id));
        CHECK(bep42_id_matches(expected, ip(v.ip)));
        CHECK(bep42_verify(expected, ip(v.ip)));
        // Different random fill: the first 21 bits and the last byte are what matter.
        const NodeId other = bep42_node_id(ip(v.ip), v.rand, random_node_id());
        CHECK_EQ(other.bytes[0], expected.bytes[0]);
        CHECK_EQ(other.bytes[1], expected.bytes[1]);
        CHECK_EQ(other.bytes[2] & 0xF8, expected.bytes[2] & 0xF8);
        CHECK_EQ(other.bytes[19], v.rand);
    }
    // An id generated for one IP does not verify for another.
    const NodeId a = hex_id(vectors[0].id);
    CHECK(!bep42_verify(a, ip("21.75.31.124")));
    CHECK(!bep42_id_matches(a, ip("124.31.75.22")));
    // The mask keeps only the low 2 bits of the first octet (then 4, 6, 8 bits).
    CHECK(!bep42_id_matches(a, ip("125.31.75.21")));  // 125 & 0x03 = 1
    CHECK(bep42_id_matches(a, ip("128.31.75.21")));   // 128 & 0x03 = 0 = 124 & 0x03
    CHECK(bep42_id_matches(a, ip("124.15.11.21")));   // 31 & 0x0f = 15, 75 & 0x3f = 11
}

TEST(bep42_random_ids_and_exemptions) {
    for (int i = 0; i < 200; ++i) {
        const IpAddress v4 = IpAddress::v4(static_cast<u32>(random_u32() | 0x01000000u));
        const NodeId id = bep42_node_id(v4);
        CHECK(bep42_id_matches(id, v4));
        std::array<u8, 16> b{};
        for (auto& x : b) x = static_cast<u8>(random_u32());
        b[0] = 0x20;
        const IpAddress v6 = IpAddress::v6(b);
        const NodeId id6 = bep42_node_id(v6);
        CHECK(bep42_id_matches(id6, v6));
        // Only the first 64 bits of an IPv6 address count.
        b[15] = static_cast<u8>(b[15] ^ 0xFF);
        CHECK(bep42_id_matches(id6, IpAddress::v6(b)));
    }
    const NodeId random = hex_id("0000000000000000000000000000000000000000");
    for (const char* local : {"10.1.2.3", "172.16.5.4", "192.168.1.1", "169.254.3.3", "127.0.0.1", "fd00::1", "fe80::1"})
        CHECK(bep42_verify(random, ip(local)));
    // v4-mapped addresses are treated as IPv4.
    const NodeId id = bep42_node_id(ip("1.2.3.4"));
    CHECK(bep42_id_matches(id, ip("::ffff:1.2.3.4")));
}

TEST(node_id_distance_helpers) {
    const NodeId zero{};
    NodeId a = zero, b = zero;
    a.bytes[0] = 0x80;
    b.bytes[19] = 0x01;
    CHECK_EQ(common_prefix_bits(zero, zero), 160);
    CHECK_EQ(common_prefix_bits(zero, a), 0);
    CHECK_EQ(common_prefix_bits(zero, b), 159);
    CHECK(closer(b, a, zero));
    CHECK(!closer(a, b, zero));
    CHECK_EQ(compare_distance(a, a, zero), 0);
    CHECK(closer(a, b, a));
    CHECK(normalized_distance(zero, a) == 0.5);
    CHECK(normalized_distance(zero, b) == 0.0);

    const NodeId self = random_node_id();
    for (int bits = 0; bits < 160; ++bits) {
        const NodeId exact = random_id_with_prefix(self, bits, true);
        CHECK_EQ(common_prefix_bits(self, exact), bits);
        const NodeId at_least = random_id_with_prefix(self, bits, false);
        CHECK(common_prefix_bits(self, at_least) >= bits);
    }
}

TEST(node_id_address_helpers) {
    CHECK_EQ(ip_prefix_key(ip("1.2.3.4")), ip_prefix_key(ip("1.2.3.200")));
    CHECK(ip_prefix_key(ip("1.2.3.4")) != ip_prefix_key(ip("1.2.4.4")));
    CHECK_EQ(ip_prefix_key(ip("2001:db8:1:2::1")), ip_prefix_key(ip("2001:db8:1:2:ffff::9")));
    CHECK(ip_prefix_key(ip("2001:db8:1:2::1")) != ip_prefix_key(ip("2001:db8:1:3::1")));

    const auto v4 = IpAddress::Family::v4;
    const auto v6 = IpAddress::Family::v6;
    CHECK(usable_endpoint(*Endpoint::parse("1.2.3.4:1"), v4));
    CHECK(!usable_endpoint(*Endpoint::parse("1.2.3.4:0"), v4));
    CHECK(!usable_endpoint(*Endpoint::parse("0.0.0.0:80"), v4));
    CHECK(!usable_endpoint(*Endpoint::parse("0.1.2.3:80"), v4));
    CHECK(!usable_endpoint(*Endpoint::parse("255.255.255.255:80"), v4));
    CHECK(!usable_endpoint(*Endpoint::parse("224.0.0.1:80"), v4));
    CHECK(!usable_endpoint(*Endpoint::parse("1.2.3.4:80"), v6));
    CHECK(usable_endpoint(*Endpoint::parse("[2001:db8::1]:80"), v6));
    CHECK(!usable_endpoint(*Endpoint::parse("[::ffff:1.2.3.4]:80"), v6));
    CHECK(!usable_endpoint(*Endpoint::parse("[ff02::1]:80"), v6));
    CHECK(!usable_endpoint(*Endpoint::parse("[::]:80"), v6));
}
