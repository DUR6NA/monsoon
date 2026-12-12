// CRC-32 / Adler-32 vectors, DEFLATE/zlib round trips (and interop with a
// stream produced by real zlib), hostile inflate input, PNG round trips.
#include <cstring>
#include <random>
#include <string>

#include "base/test.hpp"
#include "gfx/png.hpp"

using namespace mn;
using namespace mn::gfx;

namespace {

Bytes random_bytes(size_t n, u32 seed) {
    std::mt19937 rng(seed);
    Bytes b(n);
    for (auto& v : b) v = u8(rng());
    return b;
}

// Text-like data: repetitive with variation, exercises matches + literals.
Bytes texty(size_t n, u32 seed) {
    static const char* words[] = {"monsoon ", "torrent ", "peer ", "piece ", "hash ", "the ",
                                  "tracker ", "choke ", "unchoke ", "\n", "bitfield ", "dht "};
    std::mt19937 rng(seed);
    Bytes b;
    while (b.size() < n) {
        const char* w = words[rng() % 12];
        b.insert(b.end(), w, w + std::strlen(w));
    }
    b.resize(n);
    return b;
}

void round_trip(const Bytes& data, int level) {
    Bytes z = deflate(data, level);
    auto back = inflate(z, data.size() + 16);
    REQUIRE(back.has_value());
    CHECK(*back == data);
    Bytes zz = zlib_compress(data, level);
    auto back2 = zlib_decompress(zz, data.size() + 16);
    REQUIRE(back2.has_value());
    CHECK(*back2 == data);
}

}  // namespace

TEST(gfx_crc32_vectors) {
    CHECK_EQ(crc32(as_bytes("")), 0u);
    CHECK_EQ(crc32(as_bytes("123456789")), 0xCBF43926u);
    CHECK_EQ(crc32(as_bytes("The quick brown fox jumps over the lazy dog")), 0x414FA339u);
    CHECK_EQ(crc32(as_bytes("a")), 0xE8B7BE43u);
    // Incremental == one shot, across the slicing-by-8 boundary.
    Bytes r = random_bytes(1000, 7);
    for (size_t split : {size_t(0), size_t(1), size_t(7), size_t(8), size_t(9), size_t(513), size_t(1000)}) {
        u32 a = crc32(ByteSpan(r.data(), split));
        CHECK_EQ(crc32(ByteSpan(r.data() + split, r.size() - split), a), crc32(r));
    }
    // IEND chunk CRC as found in every PNG.
    CHECK_EQ(crc32(as_bytes("IEND")), 0xAE426082u);
}

TEST(gfx_adler32_vectors) {
    CHECK_EQ(adler32(as_bytes("")), 1u);
    CHECK_EQ(adler32(as_bytes("Wikipedia")), 0x11E60398u);
    CHECK_EQ(adler32(as_bytes("abc")), 0x024D0127u);
    // Long run of 0xFF exercises the modulo deferral; compare to a naive reference.
    Bytes big(1 << 20, 0xFF);
    u32 a = 1, b = 0;
    for (u8 v : big) {
        a = (a + v) % 65521;
        b = (b + a) % 65521;
    }
    CHECK_EQ(adler32(big), (b << 16) | a);
    Bytes r = random_bytes(100000, 3);
    CHECK_EQ(adler32(ByteSpan(r.data() + 40000, 60000), adler32(ByteSpan(r.data(), 40000))), adler32(r));
}

TEST(gfx_deflate_round_trip) {
    round_trip({}, 6);
    round_trip({42}, 6);
    for (int level = 0; level <= 9; ++level) {
        round_trip(texty(5000, u32(level)), level);
        round_trip(random_bytes(3000, u32(level)), level);
    }
    // Crosses stored-block (65535) and token-block boundaries.
    round_trip(texty(400000, 11), 6);
    round_trip(random_bytes(200000, 12), 6);
    round_trip(Bytes(300000, 0x55), 9);
    round_trip(Bytes(70000, 0), 0);
    // Repetitive data must actually compress.
    CHECK(deflate(texty(100000, 5), 6).size() < 30000);
    CHECK(deflate(Bytes(100000, 7), 6).size() < 500);
}

TEST(gfx_inflate_real_zlib_stream) {
    // python: zlib.compress(b"hello hello hello hello, monsoon!" * 3, 9)
    const u8 z[] = {0x78, 0xda, 0xcb, 0x48, 0xcd, 0xc9, 0xc9, 0x57, 0xc8, 0x40, 0x27, 0x75,
                    0x14, 0x72, 0xf3, 0xf3, 0x8a, 0xf3, 0xf3, 0xf3, 0x14, 0x33, 0x28, 0x56,
                    0x00, 0x00, 0x26, 0x48, 0x24, 0x73};
    auto out = zlib_decompress(ByteSpan(z, sizeof(z)));
    REQUIRE(out.has_value());
    std::string s(out->begin(), out->end());
    std::string want;
    for (int i = 0; i < 3; ++i) want += "hello hello hello hello, monsoon!";
    CHECK_EQ(s, want);
}

TEST(gfx_inflate_rejects_hostile_input) {
    Bytes good = zlib_compress(texty(20000, 9), 6);
    // Corrupt checksum.
    Bytes bad = good;
    bad.back() ^= 1;
    CHECK(!zlib_decompress(bad).has_value());
    // Truncation.
    CHECK(!zlib_decompress(ByteSpan(good.data(), good.size() / 2)).has_value());
    // Output limit.
    CHECK(!zlib_decompress(good, 1000).has_value());
    // Garbage never crashes.
    std::mt19937 rng(99);
    for (int i = 0; i < 2000; ++i) {
        Bytes g = random_bytes(size_t(rng() % 300), u32(i));
        (void)inflate(g, 1 << 16);
        if (g.size() > 2) {
            g[0] = 0x78;
            g[1] = 0x9c;
            (void)zlib_decompress(g, 1 << 16);
        }
    }
    // Bit flips in a valid stream never crash.
    for (int i = 0; i < 500; ++i) {
        Bytes f = good;
        f[2 + rng() % (f.size() - 2)] ^= u8(1u << (rng() % 8));
        (void)zlib_decompress(f, 1 << 20);
    }
}

TEST(gfx_png_round_trip) {
    // RGBA with varied alpha.
    const int w = 97, h = 61;
    Bytes img(size_t(w) * h * 4);
    std::mt19937 rng(5);
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            u8* p = &img[(size_t(y) * w + x) * 4];
            p[0] = u8(x * 2);
            p[1] = u8(y * 4);
            p[2] = u8(rng());
            p[3] = u8((x + y) * 3);
        }
    Bytes png = encode_png(img.data(), w, h);
    auto dec = decode_png(png);
    REQUIRE(dec.has_value());
    CHECK_EQ(dec->width, w);
    CHECK_EQ(dec->height, h);
    CHECK(dec->rgba == img);

    // Opaque image takes the RGB path; also a custom stride.
    const int stride = w * 4 + 12;
    Bytes op(size_t(stride) * h, 0xEE);
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            u8* p = &op[size_t(y) * stride + size_t(x) * 4];
            p[0] = u8(x);
            p[1] = u8(255 - y);
            p[2] = u8(x ^ y);
            p[3] = 255;
        }
    Bytes png2 = encode_png(op.data(), w, h, stride);
    CHECK_EQ(png2[25], 2);  // IHDR colour type: RGB
    auto dec2 = decode_png(png2);
    REQUIRE(dec2.has_value());
    for (int y = 0; y < h; ++y)
        CHECK(std::memcmp(&dec2->rgba[size_t(y) * w * 4], &op[size_t(y) * stride], size_t(w) * 4) == 0);

    // A corrupted chunk CRC is rejected.
    Bytes broken = png2;
    broken[40] ^= 0x10;
    CHECK(!decode_png(broken).has_value());
}

TEST(gfx_png_ui_screenshot_size) {
    // Synthetic 1280x800 UI: flat panels, rounded-ish cards, a gradient, text-like noise.
    const int w = 1280, h = 800;
    Bytes img(size_t(w) * h * 4);
    std::mt19937 rng(1);
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            u8* p = &img[(size_t(y) * w + x) * 4];
            u8 r = 14, g = 17, b = 22;
            if (x > 40 && x < 600 && y > 60 && y < 400) r = 24, g = 28, b = 36;
            if (x > 640 && x < 1240 && y > 60 && y < 400) {
                r = u8(30 + x / 20);
                g = u8(40 + y / 10);
                b = 90;
            }
            if (y > 450 && y < 760 && (x / 6 + y / 9) % 7 == 0 && (rng() & 3)) r = g = b = 200;
            p[0] = r;
            p[1] = g;
            p[2] = b;
            p[3] = 255;
        }
    Bytes png = encode_png(img.data(), w, h);
    std::fprintf(stderr, "    synthetic UI screenshot: %zu bytes\n", png.size());
    CHECK(png.size() < 400 * 1024);
    auto dec = decode_png(png);
    REQUIRE(dec.has_value());
    CHECK(dec->rgba == img);
}
