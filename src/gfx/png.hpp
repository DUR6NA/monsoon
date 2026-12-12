// PNG encoding with a self-contained DEFLATE compressor (LZ77 with hash
// chains and lazy matching, dynamic Huffman blocks), CRC-32 and Adler-32,
// plus an inflate decoder and RGBA8 PNG reader (used by tests and tools).
#pragma once

#include <optional>
#include <string_view>

#include "base/error.hpp"
#include "base/types.hpp"

namespace mn::gfx {

u32 crc32(ByteSpan data, u32 crc = 0);
u32 adler32(ByteSpan data, u32 adler = 1);

// Raw DEFLATE (RFC 1951). level 0 = stored, 1..9 = speed/ratio trade-off.
Bytes deflate(ByteSpan data, int level = 6);
// zlib stream (RFC 1950): header + DEFLATE + Adler-32.
Bytes zlib_compress(ByteSpan data, int level = 6);

// Decoders treat input as hostile: bounded output, every length checked.
std::optional<Bytes> inflate(ByteSpan data, size_t max_output = 256u << 20);
std::optional<Bytes> zlib_decompress(ByteSpan data, size_t max_output = 256u << 20);

// RGBA8 image (straight alpha), rows top to bottom. `stride` in bytes (0 = width*4).
Bytes encode_png(const u8* rgba, int width, int height, int stride = 0, int level = 6);
Error write_png(std::string_view path, const u8* rgba, int width, int height, int stride = 0);

struct Image {
    int width = 0;
    int height = 0;
    Bytes rgba;  // width * height * 4
};
// Decodes 8-bit RGBA/RGB/grey(+alpha) non-interlaced PNGs into RGBA8.
std::optional<Image> decode_png(ByteSpan png);

}  // namespace mn::gfx
