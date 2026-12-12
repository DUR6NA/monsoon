#include "font/face.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>

#include "base/byte_io.hpp"
#include "base/encoding.hpp"
#include "base/strings.hpp"

namespace mn::font {

namespace {

constexpr u32 tag(const char (&s)[5]) {
    return (u32(u8(s[0])) << 24) | (u32(u8(s[1])) << 16) | (u32(u8(s[2])) << 8) | u32(u8(s[3]));
}

constexpr u32 kMaxTables = 512;
constexpr u32 kMaxCollection = 4096;
constexpr int kMaxCompositeDepth = 8;
constexpr size_t kMaxGlyphPoints = 1u << 17;

// Bounds-checked big-endian reads that yield 0 outside the span.
inline bool has(ByteSpan s, size_t off, size_t n) { return off <= s.size() && n <= s.size() - off; }
inline u8 rd8(ByteSpan s, size_t off) { return off < s.size() ? s[off] : u8{0}; }
inline u16 rd16(ByteSpan s, size_t off) { return has(s, off, 2) ? load_be16(s.data() + off) : u16{0}; }
inline i16 rdi16(ByteSpan s, size_t off) { return static_cast<i16>(rd16(s, off)); }
inline u32 rd32(ByteSpan s, size_t off) { return has(s, off, 4) ? load_be32(s.data() + off) : u32{0}; }
inline ByteSpan sub_from(ByteSpan s, size_t off) { return off <= s.size() ? s.subspan(off) : ByteSpan{}; }

std::string utf16be_to_utf8(ByteSpan b) {
    std::string out;
    size_t n = b.size() / 2;
    for (size_t i = 0; i < n; ++i) {
        char32_t c = load_be16(b.data() + 2 * i);
        if (c >= 0xD800 && c <= 0xDBFF && i + 1 < n) {
            char32_t lo = load_be16(b.data() + 2 * (i + 1));
            if (lo >= 0xDC00 && lo <= 0xDFFF) {
                c = 0x10000 + ((c - 0xD800) << 10) + (lo - 0xDC00);
                ++i;
            } else {
                c = 0xFFFD;
            }
        } else if (c >= 0xD800 && c <= 0xDFFF) {
            c = 0xFFFD;
        }
        if (c == 0) continue;
        utf8_append(out, c);
    }
    return out;
}

// Mac Roman upper half -> Unicode.
constexpr char16_t kMacRoman[128] = {
    0x00C4, 0x00C5, 0x00C7, 0x00C9, 0x00D1, 0x00D6, 0x00DC, 0x00E1, 0x00E0, 0x00E2, 0x00E4, 0x00E3, 0x00E5,
    0x00E7, 0x00E9, 0x00E8, 0x00EA, 0x00EB, 0x00ED, 0x00EC, 0x00EE, 0x00EF, 0x00F1, 0x00F3, 0x00F2, 0x00F4,
    0x00F6, 0x00F5, 0x00FA, 0x00F9, 0x00FB, 0x00FC, 0x2020, 0x00B0, 0x00A2, 0x00A3, 0x00A7, 0x2022, 0x00B6,
    0x00DF, 0x00AE, 0x00A9, 0x2122, 0x00B4, 0x00A8, 0x2260, 0x00C6, 0x00D8, 0x221E, 0x00B1, 0x2264, 0x2265,
    0x00A5, 0x00B5, 0x2202, 0x2211, 0x220F, 0x03C0, 0x222B, 0x00AA, 0x00BA, 0x03A9, 0x00E6, 0x00F8, 0x00BF,
    0x00A1, 0x00AC, 0x221A, 0x0192, 0x2248, 0x2206, 0x00AB, 0x00BB, 0x2026, 0x00A0, 0x00C0, 0x00C3, 0x00D5,
    0x0152, 0x0153, 0x2013, 0x2014, 0x201C, 0x201D, 0x2018, 0x2019, 0x00F7, 0x25CA, 0x00FF, 0x0178, 0x2044,
    0x20AC, 0x2039, 0x203A, 0xFB01, 0xFB02, 0x2021, 0x00B7, 0x201A, 0x201E, 0x2030, 0x00C2, 0x00CA, 0x00C1,
    0x00CB, 0x00C8, 0x00CD, 0x00CE, 0x00CF, 0x00CC, 0x00D3, 0x00D4, 0xF8FF, 0x00D2, 0x00DA, 0x00DB, 0x00D9,
    0x0131, 0x02C6, 0x02DC, 0x00AF, 0x02D8, 0x02D9, 0x02DA, 0x00B8, 0x02DD, 0x02DB, 0x02C7,
};

std::string macroman_to_utf8(ByteSpan b) {
    std::string out;
    for (u8 c : b) {
        if (c == 0) continue;
        if (c < 0x80) out += static_cast<char>(c);
        else utf8_append(out, kMacRoman[c - 0x80]);
    }
    return out;
}

int popcount16(u16 v) { return std::popcount(static_cast<unsigned>(v)); }

// --- OpenType common layout tables ---

// Coverage index of `g` or -1.
int coverage_index(ByteSpan t, size_t cov, GlyphId g) {
    u16 format = rd16(t, cov);
    if (format == 1) {
        u32 count = rd16(t, cov + 2);
        size_t base = cov + 4;
        if (!has(t, base, static_cast<size_t>(count) * 2)) count = static_cast<u32>((t.size() > base ? t.size() - base : 0) / 2);
        u32 lo = 0, hi = count;
        while (lo < hi) {
            u32 mid = (lo + hi) / 2;
            u16 v = load_be16(t.data() + base + static_cast<size_t>(mid) * 2);
            if (v == g) return static_cast<int>(mid);
            if (v < g) lo = mid + 1;
            else hi = mid;
        }
        return -1;
    }
    if (format == 2) {
        u32 count = rd16(t, cov + 2);
        size_t base = cov + 4;
        if (!has(t, base, static_cast<size_t>(count) * 6)) count = static_cast<u32>((t.size() > base ? t.size() - base : 0) / 6);
        u32 lo = 0, hi = count;
        while (lo < hi) {
            u32 mid = (lo + hi) / 2;
            const u8* r = t.data() + base + static_cast<size_t>(mid) * 6;
            u16 start = load_be16(r), end = load_be16(r + 2);
            if (g < start) hi = mid;
            else if (g > end) lo = mid + 1;
            else return static_cast<int>(load_be16(r + 4) + (g - start));
        }
        return -1;
    }
    return -1;
}

u32 class_of(ByteSpan t, size_t cd, GlyphId g) {
    u16 format = rd16(t, cd);
    if (format == 1) {
        u32 start = rd16(t, cd + 2), count = rd16(t, cd + 4);
        if (g < start || g - start >= count) return 0;
        return rd16(t, cd + 6 + static_cast<size_t>(g - start) * 2);
    }
    if (format == 2) {
        u32 count = rd16(t, cd + 2);
        size_t base = cd + 4;
        if (!has(t, base, static_cast<size_t>(count) * 6)) count = static_cast<u32>((t.size() > base ? t.size() - base : 0) / 6);
        u32 lo = 0, hi = count;
        while (lo < hi) {
            u32 mid = (lo + hi) / 2;
            const u8* r = t.data() + base + static_cast<size_t>(mid) * 6;
            u16 start = load_be16(r), end = load_be16(r + 2);
            if (g < start) hi = mid;
            else if (g > end) lo = mid + 1;
            else return load_be16(r + 4);
        }
    }
    return 0;
}

i32 value_x_advance(ByteSpan t, size_t rec, u16 format) {
    if (!(format & 0x4)) return 0;
    return rdi16(t, rec + static_cast<size_t>(popcount16(static_cast<u16>(format & 0x3))) * 2);
}

}  // namespace

// --- loading -------------------------------------------------------------------

u32 Face::face_count(ByteSpan d) {
    if (d.size() < 12) return 0;
    u32 t = load_be32(d.data());
    if (t == tag("ttcf")) {
        u32 n = load_be32(d.data() + 8);
        if (n == 0 || n > kMaxCollection || !has(d, 12, static_cast<size_t>(n) * 4)) return 0;
        return n;
    }
    if (t == 0x00010000 || t == tag("OTTO") || t == tag("true")) return 1;
    return 0;
}

std::unique_ptr<Face> Face::load(std::shared_ptr<const FontData> data, u32 index, Error* err) {
    if (!data) {
        if (err) *err = Error(Errc::invalid_argument, "no font data");
        return nullptr;
    }
    std::unique_ptr<Face> f(new Face());
    f->data_ = std::move(data);
    f->file_ = f->data_->bytes();
    if (Error e = f->parse(index)) {
        if (err) *err = std::move(e);
        return nullptr;
    }
    return f;
}

ByteSpan Face::table(std::string_view t) const {
    if (t.size() != 4) return {};
    u32 want = (u32(u8(t[0])) << 24) | (u32(u8(t[1])) << 16) | (u32(u8(t[2])) << 8) | u32(u8(t[3]));
    for (const auto& r : tables_)
        if (r.tag == want) return r.span;
    return {};
}

Error Face::parse(u32 index) {
    const ByteSpan d = file_;
    index_ = index;
    u32 n_faces = face_count(d);
    if (n_faces == 0) return Error(Errc::unsupported, "not an OpenType/TrueType font");
    if (index >= n_faces) return Error(Errc::invalid_argument, "face index out of range");
    size_t dir = 0;
    if (load_be32(d.data()) == tag("ttcf")) dir = rd32(d, 12 + static_cast<size_t>(index) * 4);
    if (!has(d, dir, 12)) return Error(Errc::protocol_error, "table directory out of bounds");
    u32 version = rd32(d, dir);
    if (version != 0x00010000 && version != tag("OTTO") && version != tag("true"))
        return Error(Errc::unsupported, "unsupported sfnt version");
    u32 ntables = rd16(d, dir + 4);
    if (ntables == 0 || ntables > kMaxTables || !has(d, dir + 12, static_cast<size_t>(ntables) * 16))
        return Error(Errc::protocol_error, "bad table directory");
    for (u32 i = 0; i < ntables; ++i) {
        size_t rec = dir + 12 + static_cast<size_t>(i) * 16;
        u32 t = rd32(d, rec);
        u32 off = rd32(d, rec + 8), len = rd32(d, rec + 12);
        if (!has(d, off, len)) {
            // Tolerate a slightly overlong final table by clamping.
            if (off < d.size()) len = static_cast<u32>(d.size() - off);
            else continue;
        }
        tables_.push_back({t, d.subspan(off, len)});
    }
    auto find = [&](u32 t) -> ByteSpan {
        for (const auto& r : tables_)
            if (r.tag == t) return r.span;
        return {};
    };
    head_ = find(tag("head"));
    maxp_ = find(tag("maxp"));
    hhea_ = find(tag("hhea"));
    hmtx_ = find(tag("hmtx"));
    cmap_ = find(tag("cmap"));
    loca_ = find(tag("loca"));
    glyf_ = find(tag("glyf"));
    os2_ = find(tag("OS/2"));
    name_ = find(tag("name"));
    post_ = find(tag("post"));
    kern_ = find(tag("kern"));
    gpos_ = find(tag("GPOS"));

    if (head_.size() < 54) return Error(Errc::protocol_error, "missing or short head table");
    if (maxp_.size() < 6) return Error(Errc::protocol_error, "missing maxp table");
    if (hhea_.size() < 36) return Error(Errc::protocol_error, "missing hhea table");
    if (cmap_.size() < 4) return Error(Errc::protocol_error, "missing cmap table");

    metrics_.units_per_em = rd16(head_, 18);
    if (metrics_.units_per_em < 16 || metrics_.units_per_em > 16384)
        return Error(Errc::protocol_error, "invalid unitsPerEm");
    metrics_.x_min = rdi16(head_, 36);
    metrics_.y_min = rdi16(head_, 38);
    metrics_.x_max = rdi16(head_, 40);
    metrics_.y_max = rdi16(head_, 42);
    long_loca_ = rdi16(head_, 50) != 0;
    num_glyphs_ = rd16(maxp_, 4);
    if (num_glyphs_ == 0) return Error(Errc::protocol_error, "font has no glyphs");
    num_hmetrics_ = rd16(hhea_, 34);
    num_hmetrics_ = std::min<u32>(num_hmetrics_, static_cast<u32>(hmtx_.size() / 4));

    ByteSpan cff = find(tag("CFF "));
    if (!glyf_.empty() && !loca_.empty()) {
        // TrueType outlines.
    } else if (!cff.empty()) {
        cff_ = std::make_unique<CffFont>();
        if (Error e = cff_->parse(cff, num_glyphs_)) return e;
        num_glyphs_ = std::min(num_glyphs_, cff_->glyph_count());
    } else if (!find(tag("CFF2")).empty()) {
        return Error(Errc::unsupported, "CFF2 outlines are not supported");
    } else {
        return Error(Errc::unsupported, "font has no glyf or CFF outlines");
    }

    if (Error e = parse_cmap()) return e;
    parse_names();
    parse_os2_and_metrics();
    parse_gpos();
    if (!has_gpos_kern_) parse_kern();
    return {};
}

Error Face::parse_cmap() {
    u32 n = rd16(cmap_, 2);
    int best = -1;
    size_t best_off = 0;
    for (u32 i = 0; i < n; ++i) {
        size_t rec = 4 + static_cast<size_t>(i) * 8;
        if (!has(cmap_, rec, 8)) break;
        u16 platform = rd16(cmap_, rec), encoding = rd16(cmap_, rec + 2);
        u32 off = rd32(cmap_, rec + 4);
        if (!has(cmap_, off, 4)) continue;
        u16 format = rd16(cmap_, off);
        int score = -1;
        bool unicode = platform == 0 || (platform == 3 && (encoding == 1 || encoding == 10));
        if (unicode && (format == 12 || format == 13)) score = format == 12 ? 100 : 40;
        else if (unicode && format == 4) score = 90;
        else if (unicode && format == 6) score = 60;
        else if (unicode && format == 0) score = 30;
        else if (platform == 3 && encoding == 0 && (format == 4 || format == 12 || format == 6)) score = 50;
        else if (platform == 1 && encoding == 0 && (format == 0 || format == 6)) score = 10;
        if (score > best) {
            best = score;
            best_off = off;
            info_.symbol_encoding = platform == 3 && encoding == 0;
            if (platform == 1) info_.symbol_encoding = false;
        }
    }
    if (best < 0) return Error(Errc::unsupported, "no usable cmap subtable");
    cmap_sub_ = sub_from(cmap_, best_off);
    cmap_format_ = rd16(cmap_sub_, 0);
    return {};
}

GlyphId Face::cmap_lookup(char32_t cp) const {
    const ByteSpan t = cmap_sub_;
    switch (cmap_format_) {
        case 0:
            return cp < 256 ? rd8(t, 6 + cp) : 0;
        case 4: {
            if (cp > 0xFFFF) return 0;
            u32 segx2 = rd16(t, 6);
            u32 segs = segx2 / 2;
            if (segs == 0 || !has(t, 14, static_cast<size_t>(segx2) * 4 + 2)) return 0;
            size_t ends = 14, starts = 16 + segx2, deltas = 16 + 2 * static_cast<size_t>(segx2),
                   ranges = 16 + 3 * static_cast<size_t>(segx2);
            // First segment whose end >= cp.
            u32 lo = 0, hi = segs;
            while (lo < hi) {
                u32 mid = (lo + hi) / 2;
                if (rd16(t, ends + static_cast<size_t>(mid) * 2) < cp) lo = mid + 1;
                else hi = mid;
            }
            if (lo >= segs) return 0;
            u32 start = rd16(t, starts + static_cast<size_t>(lo) * 2);
            if (cp < start) return 0;
            u16 delta = rd16(t, deltas + static_cast<size_t>(lo) * 2);
            u16 range = rd16(t, ranges + static_cast<size_t>(lo) * 2);
            if (range == 0) return static_cast<u16>(cp + delta);
            size_t addr = ranges + static_cast<size_t>(lo) * 2 + range + static_cast<size_t>(cp - start) * 2;
            u16 g = rd16(t, addr);
            return g ? static_cast<u16>(g + delta) : 0;
        }
        case 6: {
            u32 first = rd16(t, 6), count = rd16(t, 8);
            if (cp < first || cp - first >= count) return 0;
            return rd16(t, 10 + static_cast<size_t>(cp - first) * 2);
        }
        case 12:
        case 13: {
            u32 groups = rd32(t, 12);
            size_t avail = t.size() > 16 ? (t.size() - 16) / 12 : 0;
            if (groups > avail) groups = static_cast<u32>(avail);
            u32 lo = 0, hi = groups;
            while (lo < hi) {
                u32 mid = (lo + hi) / 2;
                size_t r = 16 + static_cast<size_t>(mid) * 12;
                u32 s = rd32(t, r), e = rd32(t, r + 4);
                if (cp < s) hi = mid;
                else if (cp > e) lo = mid + 1;
                else {
                    u32 g = rd32(t, r + 8);
                    return cmap_format_ == 12 ? g + (cp - s) : g;
                }
            }
            return 0;
        }
        default:
            return 0;
    }
}

GlyphId Face::glyph_index(char32_t cp) const {
    if (cp > 0x10FFFF) return 0;
    GlyphId g = cmap_lookup(cp);
    if (g == 0 && info_.symbol_encoding && cp < 0x100) g = cmap_lookup(cp + 0xF000);
    return g < num_glyphs_ ? g : 0;
}

void Face::for_each_mapped_range(const std::function<void(char32_t, char32_t)>& fn) const {
    const ByteSpan t = cmap_sub_;
    auto emit_filtered = [&](char32_t first, char32_t last) {
        // Emits sub-ranges whose glyph is non-zero (bounded: callers pass <= 64K).
        char32_t run_start = 0;
        bool in_run = false;
        for (char32_t c = first;; ++c) {
            bool mapped = cmap_lookup(c) != 0;
            if (mapped && !in_run) {
                run_start = c;
                in_run = true;
            } else if (!mapped && in_run) {
                fn(run_start, c - 1);
                in_run = false;
            }
            if (c == last) break;
        }
        if (in_run) fn(run_start, last);
    };
    switch (cmap_format_) {
        case 0:
            emit_filtered(0, 255);
            break;
        case 4: {
            u32 segx2 = rd16(t, 6), segs = segx2 / 2;
            if (!has(t, 14, static_cast<size_t>(segx2) * 4 + 2)) return;
            for (u32 i = 0; i < segs; ++i) {
                u32 end = rd16(t, 14 + static_cast<size_t>(i) * 2);
                u32 start = rd16(t, 16 + segx2 + static_cast<size_t>(i) * 2);
                u16 range = rd16(t, 16 + 3 * static_cast<size_t>(segx2) + static_cast<size_t>(i) * 2);
                if (start > end) continue;
                if (start == 0xFFFF) continue;
                if (end == 0xFFFF) end = 0xFFFE;
                if (range == 0) fn(start, end);
                else emit_filtered(start, end);
            }
            break;
        }
        case 6: {
            u32 first = rd16(t, 6), count = rd16(t, 8);
            if (count) emit_filtered(first, std::min<u32>(first + count - 1, 0x10FFFF));
            break;
        }
        case 12:
        case 13: {
            u32 groups = rd32(t, 12);
            size_t avail = t.size() > 16 ? (t.size() - 16) / 12 : 0;
            if (groups > avail) groups = static_cast<u32>(avail);
            for (u32 i = 0; i < groups; ++i) {
                size_t r = 16 + static_cast<size_t>(i) * 12;
                u32 s = rd32(t, r), e = rd32(t, r + 4);
                if (s > e || s > 0x10FFFF) continue;
                fn(s, std::min<u32>(e, 0x10FFFF));
            }
            break;
        }
        default:
            break;
    }
}

void Face::parse_names() {
    const ByteSpan t = name_;
    u32 count = rd16(t, 2);
    size_t strings = rd16(t, 4);
    auto best_name = [&](u16 id) -> std::string {
        int best = -1;
        std::string result;
        for (u32 i = 0; i < count; ++i) {
            size_t rec = 6 + static_cast<size_t>(i) * 12;
            if (!has(t, rec, 12)) break;
            u16 platform = rd16(t, rec), encoding = rd16(t, rec + 2), lang = rd16(t, rec + 4),
                name_id = rd16(t, rec + 6), len = rd16(t, rec + 8), off = rd16(t, rec + 10);
            if (name_id != id) continue;
            int score = -1;
            if (platform == 3 && (encoding == 1 || encoding == 10)) score = lang == 0x0409 ? 100 : 80;
            else if (platform == 0) score = 70;
            else if (platform == 1 && encoding == 0 && lang == 0) score = 60;
            else if (platform == 3 && encoding == 0) score = 50;
            if (score <= best) continue;
            size_t pos = strings + off;
            if (!has(t, pos, len)) continue;
            ByteSpan raw = t.subspan(pos, len);
            std::string s = platform == 1 ? macroman_to_utf8(raw) : utf16be_to_utf8(raw);
            if (s.empty()) continue;
            best = score;
            result = std::move(s);
        }
        return std::string(trim(result));
    };
    info_.family = best_name(16);
    if (info_.family.empty()) info_.family = best_name(1);
    info_.subfamily = best_name(17);
    if (info_.subfamily.empty()) info_.subfamily = best_name(2);
    info_.full_name = best_name(4);
    info_.postscript_name = best_name(6);
    if (info_.family.empty()) info_.family = info_.postscript_name;
}

void Face::parse_os2_and_metrics() {
    const ByteSpan o = os2_;
    const u16 mac_style = rd16(head_, 44);
    i16 hhea_asc = rdi16(hhea_, 4), hhea_desc = rdi16(hhea_, 6), hhea_gap = rdi16(hhea_, 8);
    bool have_os2 = o.size() >= 78;
    if (have_os2) {
        u16 version = rd16(o, 0);
        u16 weight = rd16(o, 4);
        if (weight > 0 && weight < 10) weight = static_cast<u16>(weight * 100);
        info_.weight = weight == 0 ? 400 : std::clamp<u16>(weight, 1, 1000);
        info_.width = std::clamp<u16>(rd16(o, 6), 1, 9);
        u16 fs_sel = rd16(o, 62);
        info_.italic = (fs_sel & 0x0001) || (fs_sel & 0x0200);
        i16 typo_asc = rdi16(o, 68), typo_desc = rdi16(o, 70), typo_gap = rdi16(o, 72);
        u16 win_asc = rd16(o, 74), win_desc = rd16(o, 76);
        metrics_.strikeout_thickness = rdi16(o, 26);
        metrics_.strikeout_position = rdi16(o, 28);
        if (version >= 2 && o.size() >= 90) {
            metrics_.x_height = rdi16(o, 86);
            metrics_.cap_height = rdi16(o, 88);
        }
        bool use_typo = (fs_sel & 0x0080) != 0;
        if (use_typo && (typo_asc != 0 || typo_desc != 0)) {
            metrics_.ascender = typo_asc;
            metrics_.descender = typo_desc;
            metrics_.line_gap = typo_gap;
        } else if (hhea_asc != 0 || hhea_desc != 0) {
            metrics_.ascender = hhea_asc;
            metrics_.descender = hhea_desc;
            metrics_.line_gap = hhea_gap;
        } else if (win_asc != 0 || win_desc != 0) {
            metrics_.ascender = static_cast<i16>(std::min<u16>(win_asc, 32767));
            metrics_.descender = static_cast<i16>(-static_cast<int>(std::min<u16>(win_desc, 32767)));
            metrics_.line_gap = 0;
        } else {
            metrics_.ascender = typo_asc;
            metrics_.descender = typo_desc;
            metrics_.line_gap = typo_gap;
        }
        // PANOSE: Latin text, proportion = monospaced.
        if (rd8(o, 32) == 2 && rd8(o, 35) == 9) info_.monospace = true;
    } else {
        info_.weight = (mac_style & 1) ? 700 : 400;
        metrics_.ascender = hhea_asc;
        metrics_.descender = hhea_desc;
        metrics_.line_gap = hhea_gap;
    }
    if (mac_style & 2) info_.italic = true;
    if (!have_os2) {
        std::string sub = to_lower(info_.subfamily);
        if (sub.find("italic") != std::string::npos || sub.find("oblique") != std::string::npos) info_.italic = true;
    }
    if (metrics_.ascender == 0 && metrics_.descender == 0) {
        metrics_.ascender = static_cast<i16>(metrics_.units_per_em * 8 / 10);
        metrics_.descender = static_cast<i16>(-static_cast<int>(metrics_.units_per_em) * 2 / 10);
    }
    if (metrics_.descender > 0) metrics_.descender = static_cast<i16>(-metrics_.descender);
    if (metrics_.line_gap < 0) metrics_.line_gap = 0;

    if (post_.size() >= 16) {
        metrics_.underline_position = rdi16(post_, 8);
        metrics_.underline_thickness = rdi16(post_, 10);
        if (rd32(post_, 12) != 0) info_.monospace = true;
    }
    if (metrics_.underline_thickness <= 0) metrics_.underline_thickness = static_cast<i16>(std::max(1, metrics_.units_per_em / 14));
    if (metrics_.underline_position == 0) metrics_.underline_position = static_cast<i16>(-static_cast<int>(metrics_.units_per_em) / 10);
    if (metrics_.strikeout_thickness <= 0) metrics_.strikeout_thickness = metrics_.underline_thickness;

    // Measure x-height / cap height from glyphs when OS/2 does not provide them.
    auto glyph_top = [&](char32_t cp) -> i16 {
        GlyphId g = glyph_index(cp);
        if (g == 0) return 0;
        Path p;
        if (!outline(g, p) || p.empty()) return 0;
        PathBounds b = p.control_bounds();
        return static_cast<i16>(std::clamp(b.y1, -32768.f, 32767.f));
    };
    if (metrics_.x_height <= 0) metrics_.x_height = glyph_top(U'x');
    if (metrics_.cap_height <= 0) metrics_.cap_height = glyph_top(U'H');
    if (metrics_.strikeout_position <= 0)
        metrics_.strikeout_position = static_cast<i16>(metrics_.x_height > 0 ? metrics_.x_height / 2 : metrics_.ascender / 3);
}

// --- metrics and outlines ---------------------------------------------------------

u16 Face::advance_width(GlyphId g) const {
    if (num_hmetrics_ == 0 || g >= num_glyphs_) return 0;
    u32 i = std::min(g, num_hmetrics_ - 1);
    return rd16(hmtx_, static_cast<size_t>(i) * 4);
}

i16 Face::left_side_bearing(GlyphId g) const {
    if (num_hmetrics_ == 0 || g >= num_glyphs_) return 0;
    if (g < num_hmetrics_) return rdi16(hmtx_, static_cast<size_t>(g) * 4 + 2);
    return rdi16(hmtx_, static_cast<size_t>(num_hmetrics_) * 4 + static_cast<size_t>(g - num_hmetrics_) * 2);
}

ByteSpan Face::glyf_data(GlyphId g) const {
    if (g >= num_glyphs_) return {};
    size_t a, b;
    if (long_loca_) {
        a = rd32(loca_, static_cast<size_t>(g) * 4);
        b = rd32(loca_, static_cast<size_t>(g) * 4 + 4);
        if (!has(loca_, static_cast<size_t>(g) * 4, 8)) return {};
    } else {
        a = static_cast<size_t>(rd16(loca_, static_cast<size_t>(g) * 2)) * 2;
        b = static_cast<size_t>(rd16(loca_, static_cast<size_t>(g) * 2 + 2)) * 2;
        if (!has(loca_, static_cast<size_t>(g) * 2, 4)) return {};
    }
    if (b <= a || b > glyf_.size()) return {};
    return glyf_.subspan(a, b - a);
}

bool Face::tt_points(GlyphId g, int depth, std::vector<TTPoint>& pts, std::vector<u32>& ends,
                     size_t& budget) const {
    if (depth > kMaxCompositeDepth) return false;
    ByteSpan gd = glyf_data(g);
    if (gd.empty()) return true;  // empty glyph
    if (gd.size() < 10) return false;
    i16 ncont = rdi16(gd, 0);
    if (ncont >= 0) {
        const size_t base = pts.size();
        const u32 n = static_cast<u32>(ncont);
        if (n == 0) return true;
        if (!has(gd, 10, static_cast<size_t>(n) * 2 + 2)) return false;
        u32 prev = 0;
        std::vector<u32> local_ends(n);
        for (u32 i = 0; i < n; ++i) {
            u32 e = rd16(gd, 10 + static_cast<size_t>(i) * 2);
            if (i > 0 && e < prev) return false;
            local_ends[i] = e;
            prev = e;
        }
        size_t npts = static_cast<size_t>(local_ends[n - 1]) + 1;
        if (npts > budget) return false;
        budget -= npts;
        size_t pos = 10 + static_cast<size_t>(n) * 2;
        u16 ins_len = rd16(gd, pos);
        pos += 2 + ins_len;
        std::vector<u8> flags(npts);
        for (size_t i = 0; i < npts;) {
            if (pos >= gd.size()) return false;
            u8 f = gd[pos++];
            flags[i++] = f;
            if (f & 0x08) {
                if (pos >= gd.size()) return false;
                u32 rep = gd[pos++];
                while (rep-- > 0 && i < npts) flags[i++] = f;
            }
        }
        pts.resize(base + npts);
        i32 v = 0;
        for (size_t i = 0; i < npts; ++i) {
            u8 f = flags[i];
            if (f & 0x02) {
                if (pos >= gd.size()) return false;
                i32 dv = gd[pos++];
                v += (f & 0x10) ? dv : -dv;
            } else if (!(f & 0x10)) {
                if (!has(gd, pos, 2)) return false;
                v += rdi16(gd, pos);
                pos += 2;
            }
            pts[base + i].x = static_cast<float>(v);
            pts[base + i].on = (f & 0x01) != 0;
        }
        v = 0;
        for (size_t i = 0; i < npts; ++i) {
            u8 f = flags[i];
            if (f & 0x04) {
                if (pos >= gd.size()) return false;
                i32 dv = gd[pos++];
                v += (f & 0x20) ? dv : -dv;
            } else if (!(f & 0x20)) {
                if (!has(gd, pos, 2)) return false;
                v += rdi16(gd, pos);
                pos += 2;
            }
            pts[base + i].y = static_cast<float>(v);
        }
        for (u32 e : local_ends) ends.push_back(static_cast<u32>(base) + e);
        return true;
    }

    // Composite glyph.
    size_t pos = 10;
    for (int guard = 0; guard < 1024; ++guard) {
        if (!has(gd, pos, 4)) return false;
        u16 flags = rd16(gd, pos);
        GlyphId child = rd16(gd, pos + 2);
        pos += 4;
        i32 arg1, arg2;
        if (flags & 0x0001) {
            if (!has(gd, pos, 4)) return false;
            if (flags & 0x0002) {
                arg1 = rdi16(gd, pos);
                arg2 = rdi16(gd, pos + 2);
            } else {
                arg1 = rd16(gd, pos);
                arg2 = rd16(gd, pos + 2);
            }
            pos += 4;
        } else {
            if (!has(gd, pos, 2)) return false;
            if (flags & 0x0002) {
                arg1 = static_cast<i8>(gd[pos]);
                arg2 = static_cast<i8>(gd[pos + 1]);
            } else {
                arg1 = gd[pos];
                arg2 = gd[pos + 1];
            }
            pos += 2;
        }
        float a = 1.f, b = 0.f, c = 0.f, d = 1.f;  // x' = a*x + c*y ; y' = b*x + d*y
        auto f2dot14 = [&](size_t p) { return static_cast<float>(rdi16(gd, p)) / 16384.f; };
        if (flags & 0x0008) {
            if (!has(gd, pos, 2)) return false;
            a = d = f2dot14(pos);
            pos += 2;
        } else if (flags & 0x0040) {
            if (!has(gd, pos, 4)) return false;
            a = f2dot14(pos);
            d = f2dot14(pos + 2);
            pos += 4;
        } else if (flags & 0x0080) {
            if (!has(gd, pos, 8)) return false;
            a = f2dot14(pos);
            b = f2dot14(pos + 2);
            c = f2dot14(pos + 4);
            d = f2dot14(pos + 6);
            pos += 8;
        }
        std::vector<TTPoint> cpts;
        std::vector<u32> cends;
        if (!tt_points(child, depth + 1, cpts, cends, budget)) return false;
        for (TTPoint& p : cpts) {
            float x = p.x, y = p.y;
            p.x = a * x + c * y;
            p.y = b * x + d * y;
        }
        float dx, dy;
        if (flags & 0x0002) {
            dx = static_cast<float>(arg1);
            dy = static_cast<float>(arg2);
            if ((flags & 0x0800) && !(flags & 0x1000)) {
                float tx = a * dx + c * dy, ty = b * dx + d * dy;
                dx = tx;
                dy = ty;
            }
        } else {
            // Point matching: parent point arg1 aligns with child point arg2.
            if (arg1 < 0 || arg2 < 0 || static_cast<size_t>(arg1) >= pts.size() ||
                static_cast<size_t>(arg2) >= cpts.size())
                return false;
            dx = pts[static_cast<size_t>(arg1)].x - cpts[static_cast<size_t>(arg2)].x;
            dy = pts[static_cast<size_t>(arg1)].y - cpts[static_cast<size_t>(arg2)].y;
        }
        u32 base = static_cast<u32>(pts.size());
        for (TTPoint& p : cpts) pts.push_back({p.x + dx, p.y + dy, p.on});
        for (u32 e : cends) ends.push_back(base + e);
        if (!(flags & 0x0020)) break;  // MORE_COMPONENTS
    }
    return true;
}

bool Face::outline(GlyphId g, Path& out) const {
    if (g >= num_glyphs_) return false;
    if (cff_) {
        Path p;
        if (!cff_->outline(g, p)) return false;
        out.append(p, Transform{});
        return true;
    }
    std::vector<TTPoint> pts;
    std::vector<u32> ends;
    size_t budget = kMaxGlyphPoints;
    if (!tt_points(g, 0, pts, ends, budget)) return false;
    u32 start = 0;
    for (u32 e : ends) {
        if (e < start || e >= pts.size()) return false;
        u32 n = e - start + 1;
        if (n >= 2) {
            const TTPoint* v = pts.data() + start;
            auto mid = [](const TTPoint& p, const TTPoint& q) { return Point{(p.x + q.x) * 0.5f, (p.y + q.y) * 0.5f}; };
            Point first;
            u32 i0, i1;  // process v[i0..i1)
            if (v[0].on) {
                first = {v[0].x, v[0].y};
                i0 = 1;
                i1 = n;
            } else if (v[n - 1].on) {
                first = {v[n - 1].x, v[n - 1].y};
                i0 = 0;
                i1 = n - 1;
            } else {
                first = mid(v[n - 1], v[0]);
                i0 = 0;
                i1 = n;
            }
            out.move_to(first.x, first.y);
            bool pending = false;
            Point ctrl{};
            for (u32 i = i0; i < i1; ++i) {
                const TTPoint& p = v[i];
                if (p.on) {
                    if (pending) out.quad_to(ctrl.x, ctrl.y, p.x, p.y);
                    else out.line_to(p.x, p.y);
                    pending = false;
                } else {
                    if (pending) {
                        Point m{(ctrl.x + p.x) * 0.5f, (ctrl.y + p.y) * 0.5f};
                        out.quad_to(ctrl.x, ctrl.y, m.x, m.y);
                    }
                    ctrl = {p.x, p.y};
                    pending = true;
                }
            }
            if (pending) out.quad_to(ctrl.x, ctrl.y, first.x, first.y);
            else out.line_to(first.x, first.y);
            out.close();
        }
        start = e + 1;
    }
    return true;
}

// --- kerning ------------------------------------------------------------------------

void Face::parse_gpos() {
    const ByteSpan t = gpos_;
    if (t.size() < 10 || rd16(t, 0) != 1) return;
    size_t script_list = rd16(t, 4), feature_list = rd16(t, 6), lookup_list = rd16(t, 8);
    if (!script_list || !feature_list || !lookup_list) return;

    // Feature kinds: 0 = kern (PairPos, type 2), 1 = mark (MarkBasePos, 4), 2 = mkmk (MarkMarkPos, 6).
    static constexpr u32 kFeatureTags[3] = {tag("kern"), tag("mark"), tag("mkmk")};
    static constexpr u16 kLookupTypes[3] = {2, 4, 6};
    u32 nfeat = rd16(t, feature_list);
    std::vector<int> kind(nfeat, -1);
    for (u32 i = 0; i < nfeat; ++i) {
        size_t rec = feature_list + 2 + static_cast<size_t>(i) * 6;
        if (!has(t, rec, 6)) break;
        u32 ft = rd32(t, rec);
        for (int k = 0; k < 3; ++k)
            if (ft == kFeatureTags[k]) kind[i] = k;
    }
    u32 nlookups = rd16(t, lookup_list);
    auto feature_lookups = [&](u32 fi, std::vector<u16>& out) {
        size_t rec = feature_list + 2 + static_cast<size_t>(fi) * 6;
        size_t ft = feature_list + rd16(t, rec + 4);
        u32 cnt = rd16(t, ft + 2);
        for (u32 k = 0; k < cnt; ++k) {
            size_t p = ft + 4 + static_cast<size_t>(k) * 2;
            if (!has(t, p, 2)) break;
            u16 li = rd16(t, p);
            if (li < nlookups) out.push_back(li);
        }
    };

    static constexpr u32 kScripts[4] = {tag("latn"), tag("cyrl"), tag("grek"), tag("DFLT")};
    std::array<std::array<std::vector<u16>, 4>, 3> idx;
    u32 nscripts = rd16(t, script_list);
    for (u32 si = 0; si < nscripts; ++si) {
        size_t rec = script_list + 2 + static_cast<size_t>(si) * 6;
        if (!has(t, rec, 6)) break;
        u32 stag = rd32(t, rec);
        int slot = -1;
        for (int k = 0; k < 4; ++k)
            if (kScripts[k] == stag) slot = k;
        if (slot < 0) continue;
        size_t script = script_list + rd16(t, rec + 4);
        size_t langsys = rd16(t, script);
        if (langsys == 0) {
            if (rd16(t, script + 2) == 0) continue;
            langsys = rd16(t, script + 4 + 4);  // first LangSys record
        }
        langsys += script;
        u16 required = rd16(t, langsys + 2);
        u32 nfi = rd16(t, langsys + 4);
        auto add = [&](u32 fi) {
            if (fi < nfeat && kind[fi] >= 0) feature_lookups(fi, idx[static_cast<size_t>(kind[fi])][static_cast<size_t>(slot)]);
        };
        if (required != 0xFFFF) add(required);
        for (u32 k = 0; k < nfi; ++k) {
            size_t p = langsys + 6 + static_cast<size_t>(k) * 2;
            if (!has(t, p, 2)) break;
            add(rd16(t, p));
        }
    }

    std::unordered_map<u32, u16> parsed;  // (kind << 16 | lookup index) -> gpos_lookups_ index
    for (size_t fk = 0; fk < 3; ++fk) {
        for (size_t slot = 0; slot < 4; ++slot) {
            auto& list = idx[fk][slot];
            std::sort(list.begin(), list.end());
            list.erase(std::unique(list.begin(), list.end()), list.end());
            for (u16 li : list) {
                u32 key = (static_cast<u32>(fk) << 16) | li;
                auto it = parsed.find(key);
                if (it == parsed.end()) {
                    size_t lookup = lookup_list + rd16(t, lookup_list + 2 + static_cast<size_t>(li) * 2);
                    u16 type = rd16(t, lookup);
                    u32 nsub = rd16(t, lookup + 4);
                    GposLookup gl;
                    for (u32 k = 0; k < nsub; ++k) {
                        size_t p = lookup + 6 + static_cast<size_t>(k) * 2;
                        if (!has(t, p, 2)) break;
                        size_t sub = lookup + rd16(t, p);
                        if (type == 9) {
                            if (rd16(t, sub) != 1 || rd16(t, sub + 2) != kLookupTypes[fk]) continue;
                            sub += rd32(t, sub + 4);
                        } else if (type != kLookupTypes[fk]) {
                            continue;
                        }
                        u16 fmt = rd16(t, sub);
                        bool ok = fk == 0 ? ((fmt == 1 || fmt == 2) && has(t, sub, 16)) : (fmt == 1 && has(t, sub, 12));
                        if (ok) gl.subtables.push_back(static_cast<u32>(sub));
                    }
                    u16 at = 0xFFFF;
                    if (!gl.subtables.empty()) {
                        gpos_lookups_.push_back(std::move(gl));
                        at = static_cast<u16>(gpos_lookups_.size() - 1);
                    }
                    it = parsed.emplace(key, at).first;
                }
                if (it->second != 0xFFFF) {
                    script_lookups_[fk][slot].push_back(it->second);
                    if (fk == 0) has_gpos_kern_ = true;
                }
            }
        }
    }
}

const std::vector<u16>* Face::lookups_for(int feature, KernScript script) const {
    static constexpr int kOrder[4][3] = {{0, 3, -1}, {1, 3, 0}, {2, 3, 0}, {3, 0, -1}};
    const auto& lists = script_lookups_[static_cast<size_t>(feature)];
    for (int s : kOrder[static_cast<int>(script)])
        if (s >= 0 && !lists[static_cast<size_t>(s)].empty()) return &lists[static_cast<size_t>(s)];
    for (const auto& l : lists)
        if (!l.empty()) return &l;
    return nullptr;
}

bool Face::mark_attach(int feature, GlyphId base, GlyphId mark, KernScript script, float& dx, float& dy) const {
    const ByteSpan t = gpos_;
    const std::vector<u16>* lookups = lookups_for(feature, script);
    if (!lookups || base >= num_glyphs_ || mark >= num_glyphs_) return false;
    for (u16 li : *lookups) {
        for (u32 sub : gpos_lookups_[li].subtables) {
            // MarkBasePos / MarkMarkPos format 1 share this layout (mark1 = the attaching mark).
            size_t mark_cov = sub + rd16(t, sub + 2), base_cov = sub + rd16(t, sub + 4);
            u32 classes = rd16(t, sub + 6);
            size_t mark_array = sub + rd16(t, sub + 8), base_array = sub + rd16(t, sub + 10);
            int mi = coverage_index(t, mark_cov, mark);
            if (mi < 0) continue;
            int bi = coverage_index(t, base_cov, base);
            if (bi < 0) continue;
            if (static_cast<u32>(mi) >= rd16(t, mark_array) || static_cast<u32>(bi) >= rd16(t, base_array)) continue;
            size_t mrec = mark_array + 2 + static_cast<size_t>(mi) * 4;
            u32 cls = rd16(t, mrec);
            size_t mark_anchor = rd16(t, mrec + 2);
            if (cls >= classes || mark_anchor == 0) continue;
            size_t base_anchor = rd16(t, base_array + 2 + (static_cast<size_t>(bi) * classes + cls) * 2);
            if (base_anchor == 0) continue;
            size_t ma = mark_array + mark_anchor, ba = base_array + base_anchor;
            if (!has(t, ma, 6) || !has(t, ba, 6)) continue;
            dx = static_cast<float>(rdi16(t, ba + 2) - rdi16(t, ma + 2));
            dy = static_cast<float>(rdi16(t, ba + 4) - rdi16(t, ma + 4));
            return true;
        }
    }
    return false;
}

bool Face::mark_to_base(GlyphId base, GlyphId mark, KernScript script, float& dx, float& dy) const {
    return mark_attach(1, base, mark, script, dx, dy);
}

bool Face::mark_to_mark(GlyphId prev_mark, GlyphId mark, KernScript script, float& dx, float& dy) const {
    return mark_attach(2, prev_mark, mark, script, dx, dy);
}

bool Face::glyph_bounds(GlyphId g, PathBounds& out) const {
    if (g >= num_glyphs_) return false;
    if (!cff_) {
        ByteSpan gd = glyf_data(g);
        if (gd.size() < 10) return false;
        out = {static_cast<float>(rdi16(gd, 2)), static_cast<float>(rdi16(gd, 4)), static_cast<float>(rdi16(gd, 6)),
               static_cast<float>(rdi16(gd, 8)), false};
        return out.x1 >= out.x0 && out.y1 >= out.y0;
    }
    Path p;
    if (!outline(g, p) || p.empty()) return false;
    out = p.control_bounds();
    return !out.empty;
}

void Face::parse_kern() {
    const ByteSpan t = kern_;
    if (t.size() < 4) return;
    u32 version = rd16(t, 0);
    size_t pos;
    u32 ntables;
    bool apple = false;
    if (version == 0) {
        ntables = rd16(t, 2);
        pos = 4;
    } else if (rd32(t, 0) == 0x00010000) {
        ntables = rd32(t, 4);
        pos = 8;
        apple = true;
    } else {
        return;
    }
    for (u32 i = 0; i < ntables && i < 64; ++i) {
        size_t len, hdr;
        u16 coverage;
        u8 format;
        bool horizontal, cross, minimum, override_ = false;
        if (!apple) {
            if (!has(t, pos, 6)) return;
            len = rd16(t, pos + 2);
            coverage = rd16(t, pos + 4);
            format = static_cast<u8>(coverage >> 8);
            horizontal = coverage & 1;
            minimum = coverage & 2;
            cross = coverage & 4;
            override_ = coverage & 8;
            hdr = 6;
        } else {
            if (!has(t, pos, 8)) return;
            len = rd32(t, pos);
            coverage = rd16(t, pos + 4);
            format = static_cast<u8>(coverage & 0xFF);
            horizontal = !(coverage & 0x8000);
            cross = coverage & 0x4000;
            minimum = coverage & 0x2000;  // variation: treat as unusable
            hdr = 8;
        }
        if (format == 0 && horizontal && !cross && !minimum) {
            size_t body = pos + hdr;
            u32 npairs = rd16(t, body);
            size_t pairs = body + 8;
            if (!has(t, pairs, static_cast<size_t>(npairs) * 6))
                npairs = static_cast<u32>(t.size() > pairs ? (t.size() - pairs) / 6 : 0);
            if (npairs) kern_subtables_.push_back({t.subspan(pairs, static_cast<size_t>(npairs) * 6), npairs, override_});
            // A format-0 subtable's u16 length overflows for large tables; derive it from npairs.
            len = std::max(len, hdr + 8 + static_cast<size_t>(npairs) * 6);
        }
        if (len == 0) return;
        pos += len;
    }
}

i32 Face::legacy_kerning(GlyphId l, GlyphId r) const {
    u32 key = (l << 16) | r;
    i32 total = 0;
    for (const auto& st : kern_subtables_) {
        u32 lo = 0, hi = st.count;
        while (lo < hi) {
            u32 mid = (lo + hi) / 2;
            u32 k = load_be32(st.pairs.data() + static_cast<size_t>(mid) * 6);
            if (k == key) {
                i32 v = static_cast<i16>(load_be16(st.pairs.data() + static_cast<size_t>(mid) * 6 + 4));
                total = st.override_ ? v : total + v;
                break;
            }
            if (k < key) lo = mid + 1;
            else hi = mid;
        }
    }
    return total;
}

i32 Face::gpos_kerning(GlyphId left, GlyphId right, KernScript script) const {
    const ByteSpan t = gpos_;
    const std::vector<u16>* lookups = lookups_for(0, script);
    if (!lookups) return 0;
    i32 total = 0;
    for (u16 li : *lookups) {
        for (u32 sub : gpos_lookups_[li].subtables) {
            u16 fmt = rd16(t, sub);
            size_t cov = sub + rd16(t, sub + 2);
            u16 vf1 = rd16(t, sub + 4), vf2 = rd16(t, sub + 6);
            size_t size1 = static_cast<size_t>(popcount16(vf1)) * 2, size2 = static_cast<size_t>(popcount16(vf2)) * 2;
            int ci = coverage_index(t, cov, left);
            if (ci < 0) continue;
            if (fmt == 1) {
                u32 nsets = rd16(t, sub + 8);
                if (static_cast<u32>(ci) >= nsets) continue;
                size_t set = sub + rd16(t, sub + 10 + static_cast<size_t>(ci) * 2);
                u32 n = rd16(t, set);
                size_t rec_size = 2 + size1 + size2;
                size_t recs = set + 2;
                if (!has(t, recs, n * rec_size)) n = static_cast<u32>(t.size() > recs ? (t.size() - recs) / rec_size : 0);
                u32 lo = 0, hi = n;
                bool found = false;
                while (lo < hi) {
                    u32 mid = (lo + hi) / 2;
                    size_t rec = recs + mid * rec_size;
                    u16 second = rd16(t, rec);
                    if (second == right) {
                        total += value_x_advance(t, rec + 2, vf1);
                        found = true;
                        break;
                    }
                    if (second < right) lo = mid + 1;
                    else hi = mid;
                }
                if (found) break;  // first matching subtable wins within a lookup
            } else if (fmt == 2) {
                size_t cd1 = sub + rd16(t, sub + 8), cd2 = sub + rd16(t, sub + 10);
                u32 c1n = rd16(t, sub + 12), c2n = rd16(t, sub + 14);
                u32 c1 = class_of(t, cd1, left), c2 = class_of(t, cd2, right);
                if (c1 >= c1n || c2 >= c2n) continue;
                size_t rec = sub + 16 + (static_cast<size_t>(c1) * c2n + c2) * (size1 + size2);
                if (!has(t, rec, size1 + size2)) continue;
                total += value_x_advance(t, rec, vf1);
                break;  // the subtable applied (even with a zero value)
            }
        }
    }
    return total;
}

i32 Face::kerning(GlyphId left, GlyphId right, KernScript script) const {
    if (left >= num_glyphs_ || right >= num_glyphs_ || !has_kerning()) return 0;
    u64 key = (static_cast<u64>(script) << 40) | (static_cast<u64>(left) << 20) | right;
    auto it = kern_cache_.find(key);
    if (it != kern_cache_.end()) return it->second;
    i32 v = has_gpos_kern_ ? gpos_kerning(left, right, script) : legacy_kerning(left, right);
    if (kern_cache_.size() > (1u << 16)) kern_cache_.clear();
    kern_cache_.emplace(key, v);
    return v;
}

}  // namespace mn::font
