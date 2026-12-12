#include "font/cff.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

#include "base/byte_io.hpp"

namespace mn::font {

namespace {

constexpr int kMaxStack = 48;
constexpr int kMaxSubrDepth = 10;
constexpr u32 kMaxOps = 1u << 20;

// Standard Encoding: character code -> SID (CFF spec, appendix B).
constexpr u8 kStdEncodingHigh[96] = {
    // 161..255 (index = code - 160); 0 = undefined
    0,   96,  97,  98,  99,  100, 101, 102, 103, 104, 105, 106, 107, 108, 109, 110,  // 160-175
    0,   111, 112, 113, 114, 0,   115, 116, 117, 118, 119, 120, 121, 122, 0,   123,  // 176-191
    0,   124, 125, 126, 127, 128, 129, 130, 131, 0,   132, 133, 0,   134, 135, 136,  // 192-207
    137, 0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,    // 208-223
    0,   138, 0,   139, 0,   0,   0,   0,   140, 141, 142, 143, 0,   0,   0,   0,    // 224-239
    0,   144, 0,   0,   0,   145, 0,   0,   146, 147, 148, 149, 0,   0,   0,   0,    // 240-255
};

u16 standard_encoding_sid(int code) {
    if (code >= 32 && code <= 126) return static_cast<u16>(code - 31);
    if (code >= 160 && code <= 255) return kStdEncodingHigh[code - 160];
    return 0;
}

u32 read_offset(ByteSpan d, size_t pos, u8 size) {
    u32 v = 0;
    for (u8 i = 0; i < size; ++i) v = (v << 8) | d[pos + i];
    return v;
}

// Parses an INDEX at `pos`. Returns false when it does not fit.
bool parse_index(ByteSpan d, size_t pos, CffIndex& out) {
    out = {};
    out.data = d;
    if (pos > d.size() || d.size() - pos < 2) return false;
    out.count = load_be16(d.data() + pos);
    if (out.count == 0) {
        out.end = pos + 2;
        return true;
    }
    if (d.size() - pos < 3) return false;
    out.off_size = d[pos + 2];
    if (out.off_size < 1 || out.off_size > 4) return false;
    out.offsets_pos = pos + 3;
    size_t table = (static_cast<size_t>(out.count) + 1) * out.off_size;
    if (d.size() - out.offsets_pos < table) return false;
    out.data_base = out.offsets_pos + table - 1;
    u32 last = read_offset(d, out.offsets_pos + static_cast<size_t>(out.count) * out.off_size, out.off_size);
    if (last < 1 || d.size() - out.data_base < last) return false;
    out.end = out.data_base + last;
    return true;
}

// A parsed DICT operand list for one operator.
struct DictOp {
    int op = -1;  // 0..21, or 1200 + escape
    double args[48];
    int n = 0;
};

// Iterates DICT entries. `fn(const DictOp&)` is called per operator.
template <class Fn>
bool parse_dict(ByteSpan d, Fn&& fn) {
    DictOp cur;
    size_t i = 0;
    while (i < d.size()) {
        u8 b0 = d[i];
        if (b0 <= 21) {
            if (b0 == 12) {
                if (i + 1 >= d.size()) return false;
                cur.op = 1200 + d[i + 1];
                i += 2;
            } else {
                cur.op = b0;
                ++i;
            }
            fn(cur);
            cur.n = 0;
            continue;
        }
        double v;
        if (b0 >= 32 && b0 <= 246) {
            v = b0 - 139;
            i += 1;
        } else if (b0 >= 247 && b0 <= 250) {
            if (i + 1 >= d.size()) return false;
            v = (b0 - 247) * 256 + d[i + 1] + 108;
            i += 2;
        } else if (b0 >= 251 && b0 <= 254) {
            if (i + 1 >= d.size()) return false;
            v = -(b0 - 251) * 256 - d[i + 1] - 108;
            i += 2;
        } else if (b0 == 28) {
            if (i + 2 >= d.size()) return false;
            v = static_cast<i16>(load_be16(d.data() + i + 1));
            i += 3;
        } else if (b0 == 29) {
            if (i + 4 >= d.size()) return false;
            v = static_cast<i32>(load_be32(d.data() + i + 1));
            i += 5;
        } else if (b0 == 30) {
            // Real number: BCD nibbles until 0xF (parsed locale-independently).
            ++i;
            bool done = false, neg = false, frac = false, in_exp = false, exp_neg = false;
            double mant = 0.0, scale = 1.0;
            int exp = 0;
            while (i < d.size() && !done) {
                u8 byte = d[i++];
                for (int k = 0; k < 2 && !done; ++k) {
                    u8 nib = k == 0 ? static_cast<u8>(byte >> 4) : static_cast<u8>(byte & 0xF);
                    if (nib <= 9) {
                        if (in_exp) {
                            exp = std::min(exp * 10 + nib, 400);
                        } else if (frac) {
                            scale *= 0.1;
                            mant += nib * scale;
                        } else {
                            mant = mant * 10.0 + nib;
                        }
                    } else if (nib == 0xA) {
                        frac = true;
                    } else if (nib == 0xB || nib == 0xC) {
                        in_exp = true;
                        exp_neg = nib == 0xC;
                    } else if (nib == 0xE) {
                        neg = true;
                    } else if (nib == 0xF) {
                        done = true;
                    }
                }
            }
            v = mant * std::pow(10.0, exp_neg ? -exp : exp);
            if (neg) v = -v;
            if (!std::isfinite(v)) v = 0;
        } else {
            return false;  // reserved
        }
        if (cur.n < 48) cur.args[cur.n++] = v;
    }
    return true;
}

u32 subr_bias(u32 count) {
    if (count < 1240) return 107;
    if (count < 33900) return 1131;
    return 32768;
}

bool to_offset(double v, size_t limit, size_t& out) {
    if (!(v >= 0) || v > static_cast<double>(limit)) return false;
    out = static_cast<size_t>(v);
    return true;
}

}  // namespace

ByteSpan CffIndex::item(u32 i) const {
    if (i >= count) return {};
    u32 a = read_offset(data, offsets_pos + static_cast<size_t>(i) * off_size, off_size);
    u32 b = read_offset(data, offsets_pos + static_cast<size_t>(i + 1) * off_size, off_size);
    if (a < 1 || b < a) return {};
    size_t start = data_base + a, stop = data_base + b;
    if (stop > end || stop > data.size()) return {};
    return data.subspan(start, stop - start);
}

Error CffFont::parse(ByteSpan cff, u32 num_glyphs) {
    cff_ = cff;
    num_glyphs_ = num_glyphs;
    if (cff.size() < 4) return Error(Errc::protocol_error, "CFF: header truncated");
    if (cff[0] != 1) return Error(Errc::unsupported, "CFF: unsupported major version");
    size_t hdr = cff[2];
    CffIndex names, top, strings;
    if (!parse_index(cff, hdr, names) || names.count < 1)
        return Error(Errc::protocol_error, "CFF: bad Name INDEX");
    if (!parse_index(cff, names.end, top) || top.count < 1)
        return Error(Errc::protocol_error, "CFF: bad Top DICT INDEX");
    if (!parse_index(cff, top.end, strings)) return Error(Errc::protocol_error, "CFF: bad String INDEX");
    if (!parse_index(cff, strings.end, global_subrs_))
        return Error(Errc::protocol_error, "CFF: bad Global Subr INDEX");

    size_t charstrings_off = 0, private_size = 0, private_off = 0, fdarray_off = 0, charset_off = 0;
    int charstring_type = 2;
    bool have_private = false;
    bool ok = parse_dict(top.item(0), [&](const DictOp& op) {
        switch (op.op) {
            case 17:
                if (op.n >= 1) to_offset(op.args[op.n - 1], cff.size(), charstrings_off);
                break;
            case 18:
                if (op.n >= 2 && to_offset(op.args[op.n - 2], cff.size(), private_size) &&
                    to_offset(op.args[op.n - 1], cff.size(), private_off))
                    have_private = true;
                break;
            case 15:
                if (op.n >= 1) to_offset(op.args[op.n - 1], cff.size(), charset_off);
                break;
            case 1206:
                if (op.n >= 1) charstring_type = static_cast<int>(op.args[0]);
                break;
            case 1230:
                cid_ = true;
                break;
            case 1236:
                if (op.n >= 1) to_offset(op.args[op.n - 1], cff.size(), fdarray_off);
                break;
            case 1237:
                if (op.n >= 1) to_offset(op.args[op.n - 1], cff.size(), fd_select_);
                break;
            default:
                break;
        }
    });
    if (!ok) return Error(Errc::protocol_error, "CFF: bad Top DICT");
    if (charstring_type != 2) return Error(Errc::unsupported, "CFF: unsupported charstring type");
    if (charstrings_off == 0 || !parse_index(cff, charstrings_off, charstrings_))
        return Error(Errc::protocol_error, "CFF: bad CharStrings INDEX");
    if (charstrings_.count == 0) return Error(Errc::protocol_error, "CFF: no glyphs");

    auto load_private = [&](size_t size, size_t off, CffIndex& subrs) {
        subrs = {};
        subrs.data = cff;
        if (off > cff.size() || cff.size() - off < size) return;
        size_t subrs_rel = 0;
        bool have = false;
        parse_dict(cff.subspan(off, size), [&](const DictOp& op) {
            if (op.op == 19 && op.n >= 1 && to_offset(op.args[op.n - 1], cff.size(), subrs_rel)) have = true;
        });
        if (have && subrs_rel > 0) {
            if (!parse_index(cff, off + subrs_rel, subrs)) subrs = {};
        }
    };

    if (cid_) {
        CffIndex fdarray;
        if (fdarray_off == 0 || !parse_index(cff, fdarray_off, fdarray) || fdarray.count == 0)
            return Error(Errc::protocol_error, "CFF: CID font without FDArray");
        if (fd_select_ == 0 || fd_select_ >= cff.size())
            return Error(Errc::protocol_error, "CFF: CID font without FDSelect");
        fd_subrs_.resize(std::min<u32>(fdarray.count, 256));
        for (u32 i = 0; i < fd_subrs_.size(); ++i) {
            size_t psize = 0, poff = 0;
            bool have = false;
            parse_dict(fdarray.item(i), [&](const DictOp& op) {
                if (op.op == 18 && op.n >= 2 && to_offset(op.args[op.n - 2], cff.size(), psize) &&
                    to_offset(op.args[op.n - 1], cff.size(), poff))
                    have = true;
            });
            if (have) load_private(psize, poff, fd_subrs_[i]);
            else fd_subrs_[i] = CffIndex{cff, 0, 0, 0, 0, 0};
        }
    } else {
        if (have_private) load_private(private_size, private_off, local_subrs_);
        else local_subrs_ = CffIndex{cff, 0, 0, 0, 0, 0};
        build_charset_map(charset_off);
    }
    return {};
}

void CffFont::build_charset_map(size_t off) {
    sid_to_glyph_.clear();
    u32 n = charstrings_.count;
    if (off == 0) {  // ISOAdobe: glyph i has SID i
        for (u32 g = 1; g < std::min<u32>(n, 229); ++g) sid_to_glyph_.emplace(static_cast<u16>(g), g);
        return;
    }
    if (off <= 2 || off >= cff_.size()) return;  // Expert charsets: no seac support
    ByteReader r(cff_.subspan(off));
    u8 format = r.u8_();
    u32 g = 1;
    if (format == 0) {
        while (g < n && r.ok()) {
            u16 sid = r.u16_();
            if (!r.ok()) break;
            sid_to_glyph_.emplace(sid, g++);
        }
    } else if (format == 1 || format == 2) {
        while (g < n && r.ok()) {
            u16 first = r.u16_();
            u32 left = format == 1 ? r.u8_() : r.u16_();
            if (!r.ok()) break;
            for (u32 k = 0; k <= left && g < n; ++k) {
                u32 sid = first + k;
                if (sid > 0xFFFF) break;
                sid_to_glyph_.emplace(static_cast<u16>(sid), g++);
            }
        }
    }
}

bool CffFont::glyph_for_standard_code(int code, u32& glyph) const {
    u16 sid = standard_encoding_sid(code);
    if (sid == 0) return false;
    auto it = sid_to_glyph_.find(sid);
    if (it == sid_to_glyph_.end()) return false;
    glyph = it->second;
    return true;
}

int CffFont::fd_for_glyph(u32 glyph) const {
    if (!cid_ || fd_select_ == 0) return 0;
    ByteReader r(cff_.subspan(fd_select_));
    u8 format = r.u8_();
    if (format == 0) {
        r.skip(glyph);
        u8 fd = r.u8_();
        return r.ok() ? fd : -1;
    }
    if (format == 3) {
        u16 nranges = r.u16_();
        if (!r.ok() || nranges == 0) return -1;
        size_t base = fd_select_ + 3;
        if (cff_.size() - base < static_cast<size_t>(nranges) * 3 + 2) return -1;
        // Binary search the last range whose first glyph <= glyph.
        u32 lo = 0, hi = nranges;
        while (hi - lo > 1) {
            u32 mid = (lo + hi) / 2;
            u16 first = load_be16(cff_.data() + base + static_cast<size_t>(mid) * 3);
            if (first <= glyph) lo = mid;
            else hi = mid;
        }
        u16 first = load_be16(cff_.data() + base + static_cast<size_t>(lo) * 3);
        u16 next = load_be16(cff_.data() + base + static_cast<size_t>(lo + 1) * 3);  // next range or sentinel
        if (glyph < first || glyph >= next) return -1;
        return cff_[base + static_cast<size_t>(lo) * 3 + 2];
    }
    return -1;
}

const CffIndex* CffFont::local_subrs_for(u32 glyph) const {
    if (!cid_) return &local_subrs_;
    int fd = fd_for_glyph(glyph);
    if (fd < 0 || static_cast<size_t>(fd) >= fd_subrs_.size()) return nullptr;
    return &fd_subrs_[static_cast<size_t>(fd)];
}

struct CffFont::Context {
    Path* path = nullptr;
    const CffIndex* local = nullptr;
    float stack[kMaxStack];
    int sp = 0;
    float x = 0.f, y = 0.f;
    int nstems = 0;
    bool width_done = false;
    bool ended = false;
    bool seac = false;
    float seac_args[4] = {};
    u32 ops = 0;
    float transient[32] = {};
    u32 rng = 0x9E3779B9u;

    void drop_first() {
        if (sp > 0) {
            std::memmove(stack, stack + 1, static_cast<size_t>(sp - 1) * sizeof(float));
            --sp;
        }
    }
    void move(float dx, float dy) {
        x += dx;
        y += dy;
        path->move_to(x, y);
    }
    void line(float dx, float dy) {
        x += dx;
        y += dy;
        path->line_to(x, y);
    }
    void curve(float dxa, float dya, float dxb, float dyb, float dxc, float dyc) {
        float x1 = x + dxa, y1 = y + dya;
        float x2 = x1 + dxb, y2 = y1 + dyb;
        x = x2 + dxc;
        y = y2 + dyc;
        path->cubic_to(x1, y1, x2, y2, x, y);
    }
};

bool CffFont::run(Context& c, ByteSpan code, int depth) const {
    if (depth > kMaxSubrDepth) return false;
    size_t i = 0;
    float* s = c.stack;
    auto need = [&](int n) { return c.sp >= n; };
    while (i < code.size()) {
        if (++c.ops > kMaxOps) return false;
        u8 b0 = code[i];
        // Operands.
        if (b0 >= 32 || b0 == 28) {
            float v;
            if (b0 <= 246 && b0 >= 32) {
                v = static_cast<float>(static_cast<int>(b0) - 139);
                i += 1;
            } else if (b0 >= 247 && b0 <= 250) {
                if (i + 1 >= code.size()) return false;
                v = static_cast<float>((b0 - 247) * 256 + code[i + 1] + 108);
                i += 2;
            } else if (b0 >= 251 && b0 <= 254) {
                if (i + 1 >= code.size()) return false;
                v = static_cast<float>(-(b0 - 251) * 256 - code[i + 1] - 108);
                i += 2;
            } else if (b0 == 28) {
                if (i + 2 >= code.size()) return false;
                v = static_cast<float>(static_cast<i16>(load_be16(code.data() + i + 1)));
                i += 3;
            } else {  // 255: 16.16 fixed
                if (i + 4 >= code.size()) return false;
                v = static_cast<float>(static_cast<i32>(load_be32(code.data() + i + 1))) / 65536.f;
                i += 5;
            }
            if (c.sp >= kMaxStack) return false;
            s[c.sp++] = v;
            continue;
        }
        ++i;
        switch (b0) {
            case 1:    // hstem
            case 3:    // vstem
            case 18:   // hstemhm
            case 23: { // vstemhm
                if (!c.width_done) {
                    if (c.sp % 2) c.drop_first();
                    c.width_done = true;
                }
                c.nstems += c.sp / 2;
                c.sp = 0;
                break;
            }
            case 19:   // hintmask
            case 20: { // cntrmask
                if (!c.width_done) {
                    if (c.sp % 2) c.drop_first();
                    c.width_done = true;
                }
                c.nstems += c.sp / 2;  // implicit vstem
                c.sp = 0;
                size_t bytes = (static_cast<size_t>(c.nstems) + 7) / 8;
                if (code.size() - i < bytes) return false;
                i += bytes;
                break;
            }
            case 21: {  // rmoveto
                if (!c.width_done) {
                    if (c.sp > 2) c.drop_first();
                    c.width_done = true;
                }
                if (!need(2)) return false;
                c.move(s[0], s[1]);
                c.sp = 0;
                break;
            }
            case 22: {  // hmoveto
                if (!c.width_done) {
                    if (c.sp > 1) c.drop_first();
                    c.width_done = true;
                }
                if (!need(1)) return false;
                c.move(s[0], 0.f);
                c.sp = 0;
                break;
            }
            case 4: {  // vmoveto
                if (!c.width_done) {
                    if (c.sp > 1) c.drop_first();
                    c.width_done = true;
                }
                if (!need(1)) return false;
                c.move(0.f, s[0]);
                c.sp = 0;
                break;
            }
            case 5: {  // rlineto
                for (int k = 0; k + 1 < c.sp; k += 2) c.line(s[k], s[k + 1]);
                c.sp = 0;
                break;
            }
            case 6:    // hlineto
            case 7: {  // vlineto
                bool horiz = b0 == 6;
                for (int k = 0; k < c.sp; ++k) {
                    if (horiz) c.line(s[k], 0.f);
                    else c.line(0.f, s[k]);
                    horiz = !horiz;
                }
                c.sp = 0;
                break;
            }
            case 8: {  // rrcurveto
                for (int k = 0; k + 5 < c.sp; k += 6) c.curve(s[k], s[k + 1], s[k + 2], s[k + 3], s[k + 4], s[k + 5]);
                c.sp = 0;
                break;
            }
            case 27: {  // hhcurveto
                int k = 0;
                float dy1 = 0.f;
                if (c.sp % 2) dy1 = s[k++];
                for (; k + 3 < c.sp; k += 4) {
                    c.curve(s[k], dy1, s[k + 1], s[k + 2], s[k + 3], 0.f);
                    dy1 = 0.f;
                }
                c.sp = 0;
                break;
            }
            case 26: {  // vvcurveto
                int k = 0;
                float dx1 = 0.f;
                if (c.sp % 2) dx1 = s[k++];
                for (; k + 3 < c.sp; k += 4) {
                    c.curve(dx1, s[k], s[k + 1], s[k + 2], 0.f, s[k + 3]);
                    dx1 = 0.f;
                }
                c.sp = 0;
                break;
            }
            case 30:    // vhcurveto
            case 31: {  // hvcurveto
                bool horiz = b0 == 31;
                int k = 0;
                while (k + 3 < c.sp) {
                    bool last = c.sp - k == 5;
                    float extra = last ? s[k + 4] : 0.f;
                    if (horiz) c.curve(s[k], 0.f, s[k + 1], s[k + 2], extra, s[k + 3]);
                    else c.curve(0.f, s[k], s[k + 1], s[k + 2], s[k + 3], extra);
                    k += last ? 5 : 4;
                    horiz = !horiz;
                }
                c.sp = 0;
                break;
            }
            case 24: {  // rcurveline
                int k = 0;
                for (; k + 7 < c.sp; k += 6) c.curve(s[k], s[k + 1], s[k + 2], s[k + 3], s[k + 4], s[k + 5]);
                if (k + 1 < c.sp) c.line(s[k], s[k + 1]);
                c.sp = 0;
                break;
            }
            case 25: {  // rlinecurve
                int k = 0;
                for (; k + 7 < c.sp; k += 2) c.line(s[k], s[k + 1]);
                if (k + 5 < c.sp) c.curve(s[k], s[k + 1], s[k + 2], s[k + 3], s[k + 4], s[k + 5]);
                c.sp = 0;
                break;
            }
            case 10:    // callsubr
            case 29: {  // callgsubr
                if (!need(1)) return false;
                const CffIndex* idx = b0 == 10 ? c.local : &global_subrs_;
                if (!idx || idx->count == 0) return false;
                double n = static_cast<double>(s[--c.sp]) + subr_bias(idx->count);
                if (!(n >= 0) || n >= idx->count) return false;
                ByteSpan sub = idx->item(static_cast<u32>(n));
                if (sub.empty()) return false;
                if (!run(c, sub, depth + 1)) return false;
                if (c.ended) return true;
                break;
            }
            case 11:  // return
                return true;
            case 14: {  // endchar
                if (!c.width_done) {
                    if (c.sp == 1 || c.sp == 5) c.drop_first();
                    c.width_done = true;
                }
                if (c.sp >= 4) {
                    c.seac = true;
                    for (int k = 0; k < 4; ++k) c.seac_args[k] = s[c.sp - 4 + k];
                }
                c.path->close();
                c.sp = 0;
                c.ended = true;
                return true;
            }
            case 12: {
                if (i >= code.size()) return false;
                u8 b1 = code[i++];
                switch (b1) {
                    case 35: {  // flex
                        if (!need(13)) return false;
                        c.curve(s[0], s[1], s[2], s[3], s[4], s[5]);
                        c.curve(s[6], s[7], s[8], s[9], s[10], s[11]);
                        c.sp = 0;
                        break;
                    }
                    case 34: {  // hflex
                        if (!need(7)) return false;
                        c.curve(s[0], 0.f, s[1], s[2], s[3], 0.f);
                        c.curve(s[4], 0.f, s[5], -s[2], s[6], 0.f);
                        c.sp = 0;
                        break;
                    }
                    case 36: {  // hflex1
                        if (!need(9)) return false;
                        c.curve(s[0], s[1], s[2], s[3], s[4], 0.f);
                        c.curve(s[5], 0.f, s[6], s[7], s[8], -(s[1] + s[3] + s[7]));
                        c.sp = 0;
                        break;
                    }
                    case 37: {  // flex1
                        if (!need(11)) return false;
                        float dx = s[0] + s[2] + s[4] + s[6] + s[8];
                        float dy = s[1] + s[3] + s[5] + s[7] + s[9];
                        c.curve(s[0], s[1], s[2], s[3], s[4], s[5]);
                        if (std::fabs(dx) > std::fabs(dy)) c.curve(s[6], s[7], s[8], s[9], s[10], -dy);
                        else c.curve(s[6], s[7], s[8], s[9], -dx, s[10]);
                        c.sp = 0;
                        break;
                    }
                    case 3:  // and
                        if (!need(2)) return false;
                        s[c.sp - 2] = (s[c.sp - 2] != 0.f && s[c.sp - 1] != 0.f) ? 1.f : 0.f;
                        --c.sp;
                        break;
                    case 4:  // or
                        if (!need(2)) return false;
                        s[c.sp - 2] = (s[c.sp - 2] != 0.f || s[c.sp - 1] != 0.f) ? 1.f : 0.f;
                        --c.sp;
                        break;
                    case 5:  // not
                        if (!need(1)) return false;
                        s[c.sp - 1] = s[c.sp - 1] == 0.f ? 1.f : 0.f;
                        break;
                    case 9:  // abs
                        if (!need(1)) return false;
                        s[c.sp - 1] = std::fabs(s[c.sp - 1]);
                        break;
                    case 10:  // add
                        if (!need(2)) return false;
                        s[c.sp - 2] += s[c.sp - 1];
                        --c.sp;
                        break;
                    case 11:  // sub
                        if (!need(2)) return false;
                        s[c.sp - 2] -= s[c.sp - 1];
                        --c.sp;
                        break;
                    case 12:  // div
                        if (!need(2)) return false;
                        s[c.sp - 2] = s[c.sp - 1] != 0.f ? s[c.sp - 2] / s[c.sp - 1] : 0.f;
                        --c.sp;
                        break;
                    case 14:  // neg
                        if (!need(1)) return false;
                        s[c.sp - 1] = -s[c.sp - 1];
                        break;
                    case 15:  // eq
                        if (!need(2)) return false;
                        s[c.sp - 2] = s[c.sp - 2] == s[c.sp - 1] ? 1.f : 0.f;
                        --c.sp;
                        break;
                    case 18:  // drop
                        if (!need(1)) return false;
                        --c.sp;
                        break;
                    case 20: {  // put
                        if (!need(2)) return false;
                        int idx = static_cast<int>(s[c.sp - 1]);
                        if (idx >= 0 && idx < 32) c.transient[idx] = s[c.sp - 2];
                        c.sp -= 2;
                        break;
                    }
                    case 21: {  // get
                        if (!need(1)) return false;
                        int idx = static_cast<int>(s[c.sp - 1]);
                        s[c.sp - 1] = (idx >= 0 && idx < 32) ? c.transient[idx] : 0.f;
                        break;
                    }
                    case 22: {  // ifelse
                        if (!need(4)) return false;
                        float r = s[c.sp - 2] <= s[c.sp - 1] ? s[c.sp - 4] : s[c.sp - 3];
                        c.sp -= 3;
                        s[c.sp - 1] = r;
                        break;
                    }
                    case 23: {  // random
                        if (c.sp >= kMaxStack) return false;
                        c.rng = c.rng * 1664525u + 1013904223u;
                        s[c.sp++] = static_cast<float>((c.rng >> 8) + 1) / 16777217.f;
                        break;
                    }
                    case 24:  // mul
                        if (!need(2)) return false;
                        s[c.sp - 2] *= s[c.sp - 1];
                        --c.sp;
                        break;
                    case 26:  // sqrt
                        if (!need(1)) return false;
                        s[c.sp - 1] = std::sqrt(std::fabs(s[c.sp - 1]));
                        break;
                    case 27:  // dup
                        if (!need(1) || c.sp >= kMaxStack) return false;
                        s[c.sp] = s[c.sp - 1];
                        ++c.sp;
                        break;
                    case 28:  // exch
                        if (!need(2)) return false;
                        std::swap(s[c.sp - 1], s[c.sp - 2]);
                        break;
                    case 29: {  // index
                        if (!need(1)) return false;
                        int idx = static_cast<int>(s[c.sp - 1]);
                        if (idx < 0) idx = 0;
                        if (idx > c.sp - 2) return false;
                        s[c.sp - 1] = s[c.sp - 2 - idx];
                        break;
                    }
                    case 30: {  // roll
                        if (!need(2)) return false;
                        int j = static_cast<int>(s[c.sp - 1]);
                        int n = static_cast<int>(s[c.sp - 2]);
                        c.sp -= 2;
                        if (n <= 0 || n > c.sp) return false;
                        j %= n;
                        if (j < 0) j += n;
                        std::rotate(s + c.sp - n, s + c.sp - j, s + c.sp);
                        break;
                    }
                    default:
                        c.sp = 0;  // unknown escape: ignore (hint-like)
                        break;
                }
                break;
            }
            default:
                // Reserved operator: clear the stack and continue, like FreeType.
                c.sp = 0;
                break;
        }
    }
    return true;  // ran off the end: treat as implicit return/endchar
}

bool CffFont::outline(u32 glyph, Path& out) const {
    if (glyph >= charstrings_.count) return false;
    ByteSpan code = charstrings_.item(glyph);
    if (code.empty()) return true;  // empty glyph
    Context c;
    c.path = &out;
    c.local = local_subrs_for(glyph);
    if (!c.local) return false;
    if (!run(c, code, 0)) {
        out.clear();
        return false;
    }
    out.close();
    if (c.seac && !cid_) {
        // Deprecated accent composition: endchar adx ady bchar achar.
        u32 base = 0, accent = 0;
        if (!glyph_for_standard_code(static_cast<int>(c.seac_args[2]), base) ||
            !glyph_for_standard_code(static_cast<int>(c.seac_args[3]), accent) || base == glyph ||
            accent == glyph)
            return true;
        Path bp, ap;
        auto sub = [&](u32 g, Path& p) {
            ByteSpan sc = charstrings_.item(g);
            if (sc.empty()) return;
            Context cc;
            cc.path = &p;
            cc.local = &local_subrs_;
            if (!run(cc, sc, 0) || cc.seac) {
                p.clear();
                return;
            }
            p.close();
        };
        sub(base, bp);
        sub(accent, ap);
        out.append(bp, Transform{});
        out.append(ap, Transform::translate(c.seac_args[0], c.seac_args[1]));
    }
    return true;
}

}  // namespace mn::font
