#include "dht/crc32c.hpp"

#include <array>

namespace mn::dht {

namespace {
constexpr std::array<u32, 256> make_table() {
    std::array<u32, 256> t{};
    for (u32 i = 0; i < 256; ++i) {
        u32 c = i;
        for (int k = 0; k < 8; ++k) c = (c & 1u) ? (c >> 1) ^ 0x82F63B78u : c >> 1;
        t[i] = c;
    }
    return t;
}
constexpr std::array<u32, 256> kTable = make_table();
}  // namespace

u32 crc32c(ByteSpan data, u32 crc) {
    // The DHT only ever checksums 4-8 bytes, so a byte-wise table is plenty.
    crc = ~crc;
    for (u8 b : data) crc = kTable[(crc ^ b) & 0xFFu] ^ (crc >> 8);
    return ~crc;
}

}  // namespace mn::dht
