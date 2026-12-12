// Helpers shared by the font tests: a small PNG writer (own deflate with fixed
// Huffman codes + LZ77), canvas compositing of layouts, and font discovery.
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <vector>

#include "base/fs.hpp"
#include "base/types.hpp"
#include "font/font.hpp"

namespace mn::font::testutil {

// --- PNG -------------------------------------------------------------------------

inline u32 crc32(const u8* d, size_t n, u32 crc = 0) {
    static const std::array<u32, 256> table = [] {
        std::array<u32, 256> t{};
        for (u32 i = 0; i < 256; ++i) {
            u32 c = i;
            for (int k = 0; k < 8; ++k) c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            t[i] = c;
        }
        return t;
    }();
    crc = ~crc;
    for (size_t i = 0; i < n; ++i) crc = table[(crc ^ d[i]) & 0xFF] ^ (crc >> 8);
    return ~crc;
}

class BitWriter {
public:
    explicit BitWriter(Bytes& out) : out_(out) {}
    void bits(u32 v, int n) {
        acc_ |= static_cast<u64>(v) << nbits_;
        nbits_ += n;
        while (nbits_ >= 8) {
            out_.push_back(static_cast<u8>(acc_));
            acc_ >>= 8;
            nbits_ -= 8;
        }
    }
    void huff(u32 code, int len) {  // Huffman codes are sent MSB first
        u32 r = 0;
        for (int i = 0; i < len; ++i) r |= ((code >> i) & 1u) << (len - 1 - i);
        bits(r, len);
    }
    void flush() {
        if (nbits_ > 0) out_.push_back(static_cast<u8>(acc_));
        acc_ = 0;
        nbits_ = 0;
    }

private:
    Bytes& out_;
    u64 acc_ = 0;
    int nbits_ = 0;
};

inline Bytes zlib_compress(const Bytes& in) {
    static constexpr u16 kLenBase[29] = {3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27,
                                         31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
    static constexpr u8 kLenExtra[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
    static constexpr u16 kDistBase[30] = {1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129,
                                          193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
    static constexpr u8 kDistExtra[30] = {0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};
    Bytes out = {0x78, 0x01};
    BitWriter bw(out);
    bw.bits(1, 1);  // final block
    bw.bits(1, 2);  // fixed Huffman
    auto lit = [&](u32 v) {
        if (v < 144) bw.huff(0x30 + v, 8);
        else if (v < 256) bw.huff(0x190 + (v - 144), 9);
        else if (v < 280) bw.huff(v - 256, 7);
        else bw.huff(0xC0 + (v - 280), 8);
    };
    constexpr u32 kWindow = 32768, kHashSize = 1u << 15;
    std::vector<i32> head(kHashSize, -1), prev(kWindow, -1);
    auto hash3 = [&](size_t i) { return ((u32(in[i]) << 10) ^ (u32(in[i + 1]) << 5) ^ in[i + 2]) & (kHashSize - 1); };
    size_t i = 0;
    const size_t n = in.size();
    auto insert = [&](size_t p) {
        if (p + 2 >= n) return;
        u32 h = hash3(p);
        prev[p % kWindow] = head[h];
        head[h] = static_cast<i32>(p);
    };
    while (i < n) {
        size_t best_len = 0, best_dist = 0;
        if (i + 2 < n) {
            i32 cand = head[hash3(i)];
            for (int chain = 0; chain < 48 && cand >= 0; ++chain) {
                size_t c = static_cast<size_t>(cand);
                if (i - c > kWindow - 1) break;
                size_t len = 0;
                while (len < 258 && i + len < n && in[c + len] == in[i + len]) ++len;
                if (len > best_len) {
                    best_len = len;
                    best_dist = i - c;
                    if (len == 258) break;
                }
                cand = prev[c % kWindow];
            }
        }
        if (best_len >= 3) {
            int lc = 28;
            while (kLenBase[lc] > best_len) --lc;
            lit(257 + static_cast<u32>(lc));
            bw.bits(static_cast<u32>(best_len - kLenBase[lc]), kLenExtra[lc]);
            int dc = 29;
            while (kDistBase[dc] > best_dist) --dc;
            bw.huff(static_cast<u32>(dc), 5);
            bw.bits(static_cast<u32>(best_dist - kDistBase[dc]), kDistExtra[dc]);
            for (size_t k = 0; k < best_len; ++k) insert(i + k);
            i += best_len;
        } else {
            lit(in[i]);
            insert(i);
            ++i;
        }
    }
    lit(256);
    bw.flush();
    u32 a = 1, b = 0;
    for (u8 v : in) {
        a = (a + v) % 65521;
        b = (b + a) % 65521;
    }
    u32 adler = (b << 16) | a;
    for (int k = 3; k >= 0; --k) out.push_back(static_cast<u8>(adler >> (8 * k)));
    return out;
}

// channels: 1 (gray) or 3 (RGB).
inline bool write_png(const std::string& path, int w, int h, int channels, const std::vector<u8>& px) {
    Bytes raw;
    raw.reserve(static_cast<size_t>(h) * (static_cast<size_t>(w) * channels + 1));
    for (int y = 0; y < h; ++y) {
        raw.push_back(0);
        const u8* row = px.data() + static_cast<size_t>(y) * static_cast<size_t>(w) * static_cast<size_t>(channels);
        raw.insert(raw.end(), row, row + static_cast<size_t>(w) * static_cast<size_t>(channels));
    }
    Bytes png = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n'};
    auto chunk = [&](const char* type, const Bytes& data) {
        u32 len = static_cast<u32>(data.size());
        for (int k = 3; k >= 0; --k) png.push_back(static_cast<u8>(len >> (8 * k)));
        size_t start = png.size();
        png.insert(png.end(), type, type + 4);
        png.insert(png.end(), data.begin(), data.end());
        u32 crc = crc32(png.data() + start, png.size() - start);
        for (int k = 3; k >= 0; --k) png.push_back(static_cast<u8>(crc >> (8 * k)));
    };
    Bytes ihdr;
    for (u32 v : {static_cast<u32>(w), static_cast<u32>(h)})
        for (int k = 3; k >= 0; --k) ihdr.push_back(static_cast<u8>(v >> (8 * k)));
    ihdr.push_back(8);
    ihdr.push_back(channels == 3 ? 2 : 0);
    ihdr.push_back(0);
    ihdr.push_back(0);
    ihdr.push_back(0);
    chunk("IHDR", ihdr);
    chunk("IDAT", zlib_compress(raw));
    chunk("IEND", {});
    return !fs::write_file_atomic(path, png);
}

// --- canvas ------------------------------------------------------------------------

struct Rgb {
    u8 r, g, b;
};

struct Canvas {
    int w, h;
    std::vector<u8> px;
    Canvas(int width, int height, Rgb bg) : w(width), h(height), px(static_cast<size_t>(width) * height * 3) {
        fill(0, 0, width, height, bg);
    }
    void fill(int x0, int y0, int fw, int fh, Rgb c) {
        for (int y = std::max(0, y0); y < std::min(h, y0 + fh); ++y)
            for (int x = std::max(0, x0); x < std::min(w, x0 + fw); ++x) {
                u8* p = &px[(static_cast<size_t>(y) * w + x) * 3];
                p[0] = c.r;
                p[1] = c.g;
                p[2] = c.b;
            }
    }
    // Draws a layout at an integral origin, blending in sRGB space like a
    // typical UI renderer with a non-sRGB swapchain, with the recommended
    // luminance-dependent alpha exponent.
    void draw(const TextEngine& eng, const Layout& lay, int ox, int oy, Rgb fg) {
        const float k = text_alpha_exponent(srgb_luminance(fg.r, fg.g, fg.b));
        u8 lut[256];
        for (int i = 0; i < 256; ++i) lut[i] = static_cast<u8>(std::lround(std::pow(i / 255.0, k) * 255.0));
        for (const PositionedGlyph& g : lay.glyphs) {
            const AtlasPage* page = eng.atlas().page(g.page);
            if (!page) continue;
            int dx = ox + static_cast<int>(std::lround(g.dst.x));
            int dy = oy + static_cast<int>(std::lround(g.dst.y));
            for (int j = 0; j < g.uv.h; ++j) {
                for (int i = 0; i < g.uv.w; ++i) {
                    int x = dx + i, y = dy + j;
                    if (x < 0 || y < 0 || x >= w || y >= h) continue;
                    u8 a = lut[page->pixels()[static_cast<size_t>(g.uv.y + j) * page->width() + g.uv.x + i]];
                    if (!a) continue;
                    u8* p = &px[(static_cast<size_t>(y) * w + x) * 3];
                    const u8 c[3] = {fg.r, fg.g, fg.b};
                    for (int ch = 0; ch < 3; ++ch) p[ch] = static_cast<u8>((p[ch] * (255 - a) + c[ch] * a + 127) / 255);
                }
            }
        }
    }
    // Nearest-neighbour zoom of a region (for inspecting anti-aliasing).
    Canvas zoom(int x0, int y0, int zw, int zh, int factor) const {
        Canvas out(zw * factor, zh * factor, {0, 0, 0});
        for (int y = 0; y < zh * factor; ++y)
            for (int x = 0; x < zw * factor; ++x) {
                int sx = std::clamp(x0 + x / factor, 0, w - 1), sy = std::clamp(y0 + y / factor, 0, h - 1);
                const u8* s = &px[(static_cast<size_t>(sy) * w + sx) * 3];
                u8* d = &out.px[(static_cast<size_t>(y) * out.w + x) * 3];
                d[0] = s[0];
                d[1] = s[1];
                d[2] = s[2];
            }
        return out;
    }
    bool save(const std::string& path) const { return write_png(path, w, h, 3, px); }
};

inline std::string samples_dir() {
#ifdef MONSOON_FONT_SAMPLES_DIR
    std::string d = MONSOON_FONT_SAMPLES_DIR;
#else
    std::string d = "font_samples";
#endif
    fs::create_directories(d);
    return d;
}

// A CFF-flavoured face: $MONSOON_TEST_CFF_FONT, else the best system font
// (prefers CID-keyed CJK fonts covering U+4E2D, then fonts with Latin 'A').
inline std::string find_cff_font() {
    if (const char* env = std::getenv("MONSOON_TEST_CFF_FONT"); env && *env) return env;
    std::string cjk, with_latin, any;
    for (const std::string& dir : SystemFontIndex::default_directories()) {
        std::error_code ec;
        std::filesystem::recursive_directory_iterator it(fs::to_path(dir),
                                                         std::filesystem::directory_options::skip_permission_denied, ec),
            end;
        for (; !ec && it != end; it.increment(ec)) {
            std::error_code fec;
            if (!it->is_regular_file(fec)) continue;
            std::string p = fs::to_utf8(it->path());
            std::string ext = p.size() > 4 ? p.substr(p.size() - 4) : "";
            for (char& c : ext) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            if (ext != ".otf" && ext != ".ttc" && ext != ".otc") continue;
            auto data = FontData::open_file(p);
            if (!data) continue;
            auto face = Face::load(data, 0);
            if (!face || !face->is_cff()) continue;
            if (face->glyph_index(0x4E2D)) {
                std::string lower = p;
                for (char& c : lower) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                if (lower.find("noto") != std::string::npos) return p;  // CID-keyed Noto CJK
                if (cjk.empty()) cjk = p;
            }
            if (with_latin.empty() && face->glyph_index('A')) with_latin = p;
            if (any.empty()) any = p;
        }
    }
    return !cjk.empty() ? cjk : !with_latin.empty() ? with_latin : any;
}

}  // namespace mn::font::testutil
