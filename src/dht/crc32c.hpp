// CRC-32C (Castagnoli). BEP 42 uses it to bind DHT node ids to IP addresses.
#pragma once

#include "base/types.hpp"

namespace mn::dht {

// Standard CRC-32C: reflected polynomial 0x82F63B78, initial value and final
// xor 0xFFFFFFFF ("123456789" -> 0xE3069283). Pass a previous result as `crc`
// to continue a running checksum over several buffers.
u32 crc32c(ByteSpan data, u32 crc = 0);

}  // namespace mn::dht
