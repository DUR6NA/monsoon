#include "gfx/png.hpp"

#include <algorithm>
#include <array>
#include <cstring>

#include "base/fs.hpp"

namespace mn::gfx {

// ---------------------------------------------------------------------------
// Checksums

namespace {

struct CrcTables {
    u32 t[8][256];
    CrcTables() {
        for (u32 i = 0; i < 256; ++i) {
            u32 c = i;
            for (int k = 0; k < 8; ++k) c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            t[0][i] = c;
        }
        for (u32 i = 0; i < 256; ++i)
            for (int s = 1; s < 8; ++s) t[s][i] = (t[s - 1][i] >> 8) ^ t[0][t[s - 1][i] & 0xFF];
    }
};

const CrcTables& crc_tables() {
    static const CrcTables tables;
    return tables;
}

}  // namespace

u32 crc32(ByteSpan data, u32 crc) {
    const auto& T = crc_tables().t;
    u32 c = ~crc;
    const u8* p = data.data();
    size_t n = data.size();
    // Slicing-by-8.
    while (n >= 8) {
        u32 a = c ^ (u32(p[0]) | u32(p[1]) << 8 | u32(p[2]) << 16 | u32(p[3]) << 24);
        u32 b = u32(p[4]) | u32(p[5]) << 8 | u32(p[6]) << 16 | u32(p[7]) << 24;
        c = T[7][a & 0xFF] ^ T[6][(a >> 8) & 0xFF] ^ T[5][(a >> 16) & 0xFF] ^ T[4][a >> 24] ^
            T[3][b & 0xFF] ^ T[2][(b >> 8) & 0xFF] ^ T[1][(b >> 16) & 0xFF] ^ T[0][b >> 24];
        p += 8;
        n -= 8;
    }
    while (n--) c = T[0][(c ^ *p++) & 0xFF] ^ (c >> 8);
    return ~c;
}

u32 adler32(ByteSpan data, u32 adler) {
    constexpr u32 kMod = 65521;
    u32 a = adler & 0xFFFF, b = adler >> 16;
    const u8* p = data.data();
    size_t n = data.size();
    while (n > 0) {
        size_t chunk = std::min<size_t>(n, 5552);  // largest n with no u32 overflow
        n -= chunk;
        while (chunk--) {
            a += *p++;
            b += a;
        }
        a %= kMod;
        b %= kMod;
    }
    return (b << 16) | a;
}

// ---------------------------------------------------------------------------
// DEFLATE tables (RFC 1951 3.2.5)

namespace {

constexpr u16 kLenBase[29] = {3,  4,  5,  6,  7,  8,  9,  10, 11,  13,  15,  17,  19,  23, 27,
                              31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
constexpr u8 kLenExtra[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2,
                              2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
constexpr u16 kDistBase[30] = {1,    2,    3,    4,    5,    7,     9,     13,    17,  25,
                               33,   49,   65,   97,   129,  193,   257,   385,   513, 769,
                               1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
constexpr u8 kDistExtra[30] = {0, 0, 0, 0, 1, 1, 2, 2,  3,  3,  4,  4,  5,  5,  6,
                               6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};
constexpr u8 kClOrder[19] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};

struct CodeTables {
    u8 len_code[259];     // length 3..258 -> 0..28
    u8 dist_code[512];    // zlib layout: (d-1) < 256 direct, else 256 + ((d-1) >> 7)
    CodeTables() {
        for (int c = 0; c < 29; ++c) {
            int n = 1 << kLenExtra[c];
            for (int k = 0; k < n && kLenBase[c] + k <= 258; ++k) len_code[kLenBase[c] + k] = u8(c);
        }
        len_code[258] = 28;
        for (int c = 0; c < 30; ++c) {
            int base = kDistBase[c] - 1, n = 1 << kDistExtra[c];
            for (int k = 0; k < n; ++k) {
                int d = base + k;
                if (d < 256) dist_code[d] = u8(c);
                else if (d < 32768) dist_code[256 + (d >> 7)] = u8(c);
            }
        }
    }
    int dist(int d) const {
        int x = d - 1;
        return x < 256 ? dist_code[x] : dist_code[256 + (x >> 7)];
    }
};

const CodeTables& code_tables() {
    static const CodeTables t;
    return t;
}

u32 reverse_bits(u32 v, int n) {
    u32 r = 0;
    for (int i = 0; i < n; ++i) {
        r = (r << 1) | (v & 1);
        v >>= 1;
    }
    return r;
}

class BitWriter {
public:
    explicit BitWriter(Bytes& out) : out_(out) {}
    void put(u32 bits, int n) {
        acc_ |= u64(bits) << count_;
        count_ += n;
        while (count_ >= 8) {
            out_.push_back(u8(acc_));
            acc_ >>= 8;
            count_ -= 8;
        }
    }
    void align() {
        if (count_ > 0) put(0, 8 - count_);
    }

private:
    Bytes& out_;
    u64 acc_ = 0;
    int count_ = 0;
};

// Huffman code lengths limited to `limit` bits for n symbols.
void build_lengths(const u32* freq, int n, int limit, u8* lens) {
    std::memset(lens, 0, size_t(n));
    int syms[288];
    int used = 0;
    for (int i = 0; i < n; ++i)
        if (freq[i]) syms[used++] = i;
    if (used == 0) return;
    if (used == 1) {
        lens[syms[0]] = 1;
        return;
    }
    std::sort(syms, syms + used, [&](int a, int b) { return freq[a] != freq[b] ? freq[a] < freq[b] : a < b; });
    // Two-queue Huffman: leaves 0..used-1 (sorted), internal nodes appended.
    u64 weight[2 * 288];
    int parent[2 * 288];
    for (int i = 0; i < used; ++i) weight[i] = freq[syms[i]];
    int leaf = 0, inner = used, next = used;
    auto pick = [&]() {
        if (leaf < used && (inner >= next || weight[leaf] <= weight[inner])) return leaf++;
        return inner++;
    };
    while (next < 2 * used - 1) {
        int a = pick(), b = pick();
        weight[next] = weight[a] + weight[b];
        parent[a] = parent[b] = next;
        ++next;
    }
    int depth[2 * 288];
    int root = next - 1;
    depth[root] = 0;
    for (int i = root - 1; i >= 0; --i) depth[i] = depth[parent[i]] + 1;
    int bl_count[64] = {};
    int max_len = 0;
    for (int i = 0; i < used; ++i) {
        int d = std::min(depth[i], 63);
        ++bl_count[d];
        max_len = std::max(max_len, d);
    }
    // Length limiting (JPEG Annex K.3 style); keeps the code complete.
    for (int i = max_len; i > limit; --i) {
        while (bl_count[i] > 0) {
            int j = i - 2;
            while (j > 0 && bl_count[j] == 0) --j;
            bl_count[i] -= 2;
            bl_count[i - 1] += 1;
            bl_count[j + 1] += 2;
            bl_count[j] -= 1;
        }
    }
    // Most frequent symbols get the shortest codes.
    int k = used - 1;
    for (int len = 1; len <= std::min(max_len, limit); ++len)
        for (int c = 0; c < bl_count[len]; ++c) lens[syms[k--]] = u8(len);
}

void canonical_codes(const u8* lens, int n, u16* codes) {
    int bl_count[16] = {};
    for (int i = 0; i < n; ++i) ++bl_count[lens[i]];
    bl_count[0] = 0;
    int next_code[16] = {};
    int code = 0;
    for (int b = 1; b < 16; ++b) {
        code = (code + bl_count[b - 1]) << 1;
        next_code[b] = code;
    }
    for (int i = 0; i < n; ++i)
        codes[i] = lens[i] ? u16(reverse_bits(u32(next_code[lens[i]]++), lens[i])) : 0;
}

struct Token {
    u16 lit_or_len;  // literal byte, or match length 3..258
    u16 dist;        // 0 = literal
};

struct Encoder {
    BitWriter& bw;
    const u8* data;

    void stored(size_t begin, size_t end, bool final) {
        if (begin == end) {
            bw.put(final ? 1 : 0, 1);
            bw.put(0, 2);
            bw.align();
            bw.put(0, 16);
            bw.put(0xFFFF, 16);
            return;
        }
        while (begin < end) {
            size_t n = std::min<size_t>(end - begin, 65535);
            bool last = final && begin + n == end;
            bw.put(last ? 1 : 0, 1);
            bw.put(0, 2);
            bw.align();
            bw.put(u32(n), 16);
            bw.put(u32(~n) & 0xFFFF, 16);
            for (size_t i = 0; i < n; ++i) bw.put(data[begin + i], 8);
            begin += n;
        }
    }

    void block(const Token* toks, size_t ntok, size_t raw_begin, size_t raw_end, bool final) {
        const CodeTables& ct = code_tables();
        u32 lf[286] = {}, df[30] = {};
        for (size_t i = 0; i < ntok; ++i) {
            const Token& t = toks[i];
            if (t.dist == 0) {
                ++lf[t.lit_or_len];
            } else {
                ++lf[257 + ct.len_code[t.lit_or_len]];
                ++df[ct.dist(t.dist)];
            }
        }
        lf[256] = 1;
        // Some decoders dislike codes with a single symbol: ensure two.
        auto ensure_two = [](u32* f, int n) {
            int c = 0;
            for (int i = 0; i < n; ++i) c += f[i] != 0;
            for (int i = 0; c < 2 && i < n; ++i)
                if (!f[i]) {
                    f[i] = 1;
                    ++c;
                }
        };
        ensure_two(df, 30);
        u8 ll[286], dl[30];
        build_lengths(lf, 286, 15, ll);
        build_lengths(df, 30, 15, dl);

        int hlit = 286;
        while (hlit > 257 && ll[hlit - 1] == 0) --hlit;
        int hdist = 30;
        while (hdist > 1 && dl[hdist - 1] == 0) --hdist;

        // Run-length encode the code lengths.
        u8 all[286 + 30];
        int nall = 0;
        for (int i = 0; i < hlit; ++i) all[nall++] = ll[i];
        for (int i = 0; i < hdist; ++i) all[nall++] = dl[i];
        struct Rle {
            u8 sym, extra;
        };
        Rle rle[286 + 30];
        int nrle = 0;
        u32 cf[19] = {};
        for (int i = 0; i < nall;) {
            u8 v = all[i];
            int run = 1;
            while (i + run < nall && all[i + run] == v) ++run;
            if (v == 0 && run >= 3) {
                int r = std::min(run, 138);
                if (r >= 11) rle[nrle++] = {18, u8(r - 11)};
                else rle[nrle++] = {17, u8(r - 3)};
                ++cf[rle[nrle - 1].sym];
                i += r;
            } else if (v != 0 && run >= 4) {
                rle[nrle++] = {v, 0};
                ++cf[v];
                int r = std::min(run - 1, 6);
                rle[nrle++] = {16, u8(r - 3)};
                ++cf[16];
                i += 1 + r;
            } else {
                rle[nrle++] = {v, 0};
                ++cf[v];
                ++i;
            }
        }
        u8 cl[19];
        build_lengths(cf, 19, 7, cl);
        int hclen = 19;
        while (hclen > 4 && cl[kClOrder[hclen - 1]] == 0) --hclen;

        // Cost of each block type in bits.
        u64 dyn = 3 + 5 + 5 + 4 + 3 * u64(hclen);
        for (int i = 0; i < nrle; ++i) {
            dyn += cl[rle[i].sym];
            dyn += rle[i].sym == 16 ? 2 : rle[i].sym == 17 ? 3 : rle[i].sym == 18 ? 7 : 0;
        }
        u64 fix = 3;
        for (int i = 0; i < 286; ++i) {
            u64 extra = i >= 257 ? kLenExtra[i - 257] : 0;
            dyn += u64(lf[i]) * (ll[i] + extra);
            int fl = i < 144 ? 8 : i < 256 ? 9 : i < 280 ? 7 : 8;
            fix += u64(lf[i]) * (u64(fl) + extra);
        }
        for (int i = 0; i < 30; ++i) {
            dyn += u64(df[i]) * (dl[i] + u64(kDistExtra[i]));
            fix += u64(df[i]) * (5 + u64(kDistExtra[i]));
        }
        u64 raw = raw_end - raw_begin;
        u64 st = raw * 8 + ((raw + 65534) / 65535) * 40 + 8;
        if (st <= dyn && st <= fix) {
            stored(raw_begin, raw_end, final);
            return;
        }

        u16 lcode[286], dcode[30];
        u8 fixed_ll[288], fixed_dl[30];
        const u8* use_ll = ll;
        const u8* use_dl = dl;
        if (fix <= dyn) {
            for (int i = 0; i < 288; ++i) fixed_ll[i] = u8(i < 144 ? 8 : i < 256 ? 9 : i < 280 ? 7 : 8);
            for (int i = 0; i < 30; ++i) fixed_dl[i] = 5;
            u16 tmp[288];
            canonical_codes(fixed_ll, 288, tmp);
            std::memcpy(lcode, tmp, sizeof(lcode));
            canonical_codes(fixed_dl, 30, dcode);
            use_ll = fixed_ll;
            use_dl = fixed_dl;
            bw.put(final ? 1 : 0, 1);
            bw.put(1, 2);
        } else {
            canonical_codes(ll, 286, lcode);
            canonical_codes(dl, 30, dcode);
            u16 ccode[19];
            canonical_codes(cl, 19, ccode);
            bw.put(final ? 1 : 0, 1);
            bw.put(2, 2);
            bw.put(u32(hlit - 257), 5);
            bw.put(u32(hdist - 1), 5);
            bw.put(u32(hclen - 4), 4);
            for (int i = 0; i < hclen; ++i) bw.put(cl[kClOrder[i]], 3);
            for (int i = 0; i < nrle; ++i) {
                bw.put(ccode[rle[i].sym], cl[rle[i].sym]);
                if (rle[i].sym == 16) bw.put(rle[i].extra, 2);
                else if (rle[i].sym == 17) bw.put(rle[i].extra, 3);
                else if (rle[i].sym == 18) bw.put(rle[i].extra, 7);
            }
        }
        for (size_t i = 0; i < ntok; ++i) {
            const Token& t = toks[i];
            if (t.dist == 0) {
                bw.put(lcode[t.lit_or_len], use_ll[t.lit_or_len]);
                continue;
            }
            int lc = ct.len_code[t.lit_or_len];
            bw.put(lcode[257 + lc], use_ll[257 + lc]);
            if (kLenExtra[lc]) bw.put(u32(t.lit_or_len - kLenBase[lc]), kLenExtra[lc]);
            int dc = ct.dist(t.dist);
            bw.put(dcode[dc], use_dl[dc]);
            if (kDistExtra[dc]) bw.put(u32(t.dist - kDistBase[dc]), kDistExtra[dc]);
        }
        bw.put(lcode[256], use_ll[256]);
    }
};

struct LevelParams {
    int max_chain;
    int nice;
    bool lazy;
};

LevelParams level_params(int level) {
    switch (std::clamp(level, 1, 9)) {
        case 1: return {4, 16, false};
        case 2: return {8, 32, false};
        case 3: return {16, 64, false};
        case 4: return {16, 64, true};
        case 5: return {32, 128, true};
        case 6: return {128, 128, true};
        case 7: return {256, 192, true};
        case 8: return {1024, 258, true};
        default: return {4096, 258, true};
    }
}

}  // namespace

Bytes deflate(ByteSpan input, int level) {
    Bytes out;
    out.reserve(input.size() / 4 + 64);
    BitWriter bw(out);
    const u8* d = input.data();
    const size_t n = input.size();
    Encoder enc{bw, d};
    if (level <= 0 || n == 0) {
        enc.stored(0, n, true);
        bw.align();
        return out;
    }

    const LevelParams lp = level_params(level);
    constexpr int kWindow = 32768;
    constexpr int kMask = kWindow - 1;
    constexpr int kHashBits = 15;
    constexpr size_t kBlockTokens = 1 << 16;
    std::vector<i32> head(size_t(1) << kHashBits, -1);
    std::vector<i32> prev(kWindow, -1);
    std::vector<Token> toks;
    toks.reserve(kBlockTokens);

    auto hash = [&](size_t p) {
        u32 v = u32(d[p]) | u32(d[p + 1]) << 8 | u32(d[p + 2]) << 16;
        return (v * 2654435761u) >> (32 - kHashBits);
    };
    size_t inserted = 0;
    auto insert_until = [&](size_t p) {
        for (; inserted < p; ++inserted) {
            if (inserted + 2 >= n) continue;
            u32 h = hash(inserted);
            prev[inserted & kMask] = head[h];
            head[h] = i32(inserted);
        }
    };
    auto find = [&](size_t i, int& best_len, int& best_dist) {
        best_len = 0;
        best_dist = 0;
        if (i + 3 > n) return;
        const int limit = int(std::min<size_t>(258, n - i));
        i32 cand = head[hash(i)];
        int chain = lp.max_chain;
        int best = 2;
        while (cand >= 0 && chain-- > 0) {
            size_t c = size_t(cand);
            if (i - c > size_t(kWindow)) break;
            if (d[c + size_t(best)] == d[i + size_t(best)] && d[c] == d[i] && d[c + 1] == d[i + 1]) {
                int l = 0;
                while (l < limit && d[c + size_t(l)] == d[i + size_t(l)]) ++l;
                if (l > best) {
                    best = l;
                    best_len = l;
                    best_dist = int(i - c);
                    if (l >= lp.nice || l == limit) break;
                }
            }
            i32 nx = prev[c & kMask];
            if (nx >= cand) break;  // stale slot (overwritten by a newer position)
            cand = nx;
        }
        if (best_len < 3) best_len = 0;
    };

    size_t i = 0, block_start = 0;
    bool cached = false;
    int clen = 0, cdist = 0;
    while (i < n) {
        int len, dist;
        if (cached) {
            len = clen;
            dist = cdist;
            cached = false;
        } else {
            insert_until(i);
            find(i, len, dist);
        }
        if (len >= 3 && lp.lazy && len < lp.nice && i + 1 < n) {
            insert_until(i + 1);
            find(i + 1, clen, cdist);
            if (clen > len) {
                toks.push_back({d[i], 0});
                ++i;
                cached = true;
            } else {
                cached = false;
            }
        }
        if (!cached) {
            if (len >= 3) {
                toks.push_back({u16(len), u16(dist)});
                i += size_t(len);
            } else {
                toks.push_back({d[i], 0});
                ++i;
            }
        }
        if (toks.size() >= kBlockTokens && i < n) {
            enc.block(toks.data(), toks.size(), block_start, i, false);
            toks.clear();
            block_start = i;
        }
    }
    enc.block(toks.data(), toks.size(), block_start, n, true);
    bw.align();
    return out;
}

Bytes zlib_compress(ByteSpan data, int level) {
    Bytes out;
    const u8 cmf = 0x78;
    u8 flevel = level < 2 ? 0 : level < 6 ? 1 : level == 6 ? 2 : 3;
    u8 flg = u8(flevel << 6);
    flg = u8(flg + (31 - (cmf * 256 + flg) % 31) % 31);
    out.push_back(cmf);
    out.push_back(flg);
    Bytes body = deflate(data, level);
    out.insert(out.end(), body.begin(), body.end());
    u32 a = adler32(data);
    out.push_back(u8(a >> 24));
    out.push_back(u8(a >> 16));
    out.push_back(u8(a >> 8));
    out.push_back(u8(a));
    return out;
}

// ---------------------------------------------------------------------------
// Inflate (decoder in the style of zlib's puff.c, with strict validation)

namespace {

struct Huff {
    u16 count[16];
    u16 symbol[288];
};

// Returns 0 for a complete code, >0 for incomplete, <0 for over-subscribed.
int build_huff(Huff& h, const u8* lens, int n) {
    std::memset(h.count, 0, sizeof(h.count));
    for (int i = 0; i < n; ++i) ++h.count[lens[i]];
    if (h.count[0] == n) return 0;
    int left = 1;
    for (int len = 1; len < 16; ++len) {
        left <<= 1;
        left -= h.count[len];
        if (left < 0) return left;
    }
    u16 offs[16];
    offs[1] = 0;
    for (int len = 1; len < 15; ++len) offs[len + 1] = u16(offs[len] + h.count[len]);
    for (int i = 0; i < n; ++i)
        if (lens[i]) h.symbol[offs[lens[i]]++] = u16(i);
    return left;
}

struct Inflater {
    ByteSpan in;
    size_t pos = 0;
    u32 bitbuf = 0;
    int bitcnt = 0;
    Bytes out;
    size_t max_out;
    bool err = false;

    int bits(int need) {
        u32 val = bitbuf;
        while (bitcnt < need) {
            if (pos >= in.size()) {
                err = true;
                return 0;
            }
            val |= u32(in[pos++]) << bitcnt;
            bitcnt += 8;
        }
        bitbuf = val >> need;
        bitcnt -= need;
        return int(val & ((1u << need) - 1));
    }

    int decode(const Huff& h) {
        int code = 0, first = 0, index = 0;
        for (int len = 1; len < 16; ++len) {
            code |= bits(1);
            if (err) return -1;
            int count = h.count[len];
            if (code - count < first) return h.symbol[index + (code - first)];
            index += count;
            first += count;
            first <<= 1;
            code <<= 1;
        }
        err = true;
        return -1;
    }

    bool stored() {
        bitbuf = 0;
        bitcnt = 0;
        if (pos + 4 > in.size()) return false;
        u32 len = u32(in[pos]) | u32(in[pos + 1]) << 8;
        u32 nlen = u32(in[pos + 2]) | u32(in[pos + 3]) << 8;
        pos += 4;
        if (len != (~nlen & 0xFFFF)) return false;
        if (pos + len > in.size() || out.size() + len > max_out) return false;
        out.insert(out.end(), in.begin() + std::ptrdiff_t(pos), in.begin() + std::ptrdiff_t(pos + len));
        pos += len;
        return true;
    }

    bool codes(const Huff& lencode, const Huff& distcode) {
        for (;;) {
            int sym = decode(lencode);
            if (sym < 0 || err) return false;
            if (sym < 256) {
                if (out.size() >= max_out) return false;
                out.push_back(u8(sym));
            } else if (sym == 256) {
                return true;
            } else {
                sym -= 257;
                if (sym >= 29) return false;
                int len = kLenBase[sym] + bits(kLenExtra[sym]);
                int ds = decode(distcode);
                if (ds < 0 || ds >= 30 || err) return false;
                size_t dist = size_t(kDistBase[ds]) + size_t(bits(kDistExtra[ds]));
                if (err || dist > out.size()) return false;
                if (out.size() + size_t(len) > max_out) return false;
                size_t from = out.size() - dist;
                for (int k = 0; k < len; ++k) out.push_back(out[from + size_t(k)]);
            }
        }
    }

    bool fixed() {
        static const auto tables = [] {
            std::pair<Huff, Huff> t{};
            u8 l[288];
            for (int i = 0; i < 288; ++i) l[i] = u8(i < 144 ? 8 : i < 256 ? 9 : i < 280 ? 7 : 8);
            build_huff(t.first, l, 288);
            u8 d[30];
            for (int i = 0; i < 30; ++i) d[i] = 5;
            build_huff(t.second, d, 30);
            return t;
        }();
        return codes(tables.first, tables.second);
    }

    bool dynamic() {
        int nlen = bits(5) + 257, ndist = bits(5) + 1, ncode = bits(4) + 4;
        if (err || nlen > 286 || ndist > 30) return false;
        u8 lengths[320] = {};
        for (int i = 0; i < ncode; ++i) lengths[kClOrder[i]] = u8(bits(3));
        if (err) return false;
        Huff lencode, distcode;
        if (build_huff(lencode, lengths, 19) != 0) return false;
        int idx = 0;
        while (idx < nlen + ndist) {
            int sym = decode(lencode);
            if (sym < 0 || err) return false;
            if (sym < 16) {
                lengths[idx++] = u8(sym);
            } else {
                int len = 0, rep;
                if (sym == 16) {
                    if (idx == 0) return false;
                    len = lengths[idx - 1];
                    rep = 3 + bits(2);
                } else if (sym == 17) {
                    rep = 3 + bits(3);
                } else {
                    rep = 11 + bits(7);
                }
                if (err || idx + rep > nlen + ndist) return false;
                while (rep--) lengths[idx++] = u8(len);
            }
        }
        if (lengths[256] == 0) return false;
        int e = build_huff(lencode, lengths, nlen);
        if (e < 0 || (e > 0 && nlen - lencode.count[0] != 1)) return false;
        e = build_huff(distcode, lengths + nlen, ndist);
        if (e < 0 || (e > 0 && ndist - distcode.count[0] != 1)) return false;
        return codes(lencode, distcode);
    }

    bool run() {
        int last;
        do {
            last = bits(1);
            int type = bits(2);
            if (err) return false;
            bool ok = type == 0 ? stored() : type == 1 ? fixed() : type == 2 ? dynamic() : false;
            if (!ok || err) return false;
        } while (!last);
        return true;
    }
};

}  // namespace

std::optional<Bytes> inflate(ByteSpan data, size_t max_output) {
    Inflater inf;
    inf.in = data;
    inf.max_out = max_output;
    if (!inf.run()) return std::nullopt;
    return std::move(inf.out);
}

std::optional<Bytes> zlib_decompress(ByteSpan data, size_t max_output) {
    if (data.size() < 6) return std::nullopt;
    u8 cmf = data[0], flg = data[1];
    if ((cmf & 0x0F) != 8 || (cmf >> 4) > 7 || (u32(cmf) * 256 + flg) % 31 != 0 || (flg & 0x20))
        return std::nullopt;
    Inflater inf;
    inf.in = data.subspan(2);
    inf.max_out = max_output;
    if (!inf.run()) return std::nullopt;
    size_t p = 2 + inf.pos;
    if (p + 4 > data.size()) return std::nullopt;
    u32 want = u32(data[p]) << 24 | u32(data[p + 1]) << 16 | u32(data[p + 2]) << 8 | u32(data[p + 3]);
    if (adler32(inf.out) != want) return std::nullopt;
    return std::move(inf.out);
}

// ---------------------------------------------------------------------------
// PNG

namespace {

constexpr u8 kPngSig[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};

void put_be32(Bytes& b, u32 v) {
    b.push_back(u8(v >> 24));
    b.push_back(u8(v >> 16));
    b.push_back(u8(v >> 8));
    b.push_back(u8(v));
}

void chunk(Bytes& out, const char type[4], ByteSpan payload) {
    put_be32(out, u32(payload.size()));
    size_t start = out.size();
    out.insert(out.end(), type, type + 4);
    out.insert(out.end(), payload.begin(), payload.end());
    put_be32(out, crc32(ByteSpan(out.data() + start, out.size() - start)));
}

u8 paeth(int a, int b, int c) {
    int p = a + b - c;
    int pa = std::abs(p - a), pb = std::abs(p - b), pc = std::abs(p - c);
    if (pa <= pb && pa <= pc) return u8(a);
    return pb <= pc ? u8(b) : u8(c);
}

}  // namespace

Bytes encode_png(const u8* rgba, int width, int height, int stride, int level) {
    if (!rgba || width <= 0 || height <= 0) return {};
    if (stride == 0) stride = width * 4;
    bool opaque = true;
    for (int y = 0; y < height && opaque; ++y) {
        const u8* row = rgba + size_t(y) * size_t(stride);
        for (int x = 0; x < width; ++x)
            if (row[x * 4 + 3] != 255) {
                opaque = false;
                break;
            }
    }
    const int bpp = opaque ? 3 : 4;
    const size_t row_bytes = size_t(width) * size_t(bpp);
    Bytes raw;
    raw.resize((row_bytes + 1) * size_t(height));
    Bytes cur(row_bytes), prior(row_bytes, 0);
    Bytes cand[5];
    for (auto& c : cand) c.resize(row_bytes);
    for (int y = 0; y < height; ++y) {
        const u8* src = rgba + size_t(y) * size_t(stride);
        if (opaque) {
            for (int x = 0; x < width; ++x) std::memcpy(&cur[size_t(x) * 3], src + x * 4, 3);
        } else {
            std::memcpy(cur.data(), src, row_bytes);
        }
        // Try every filter, keep the one with the smallest sum of |signed bytes|.
        u64 best_score = ~0ull;
        int best = 0;
        for (int f = 0; f < 5; ++f) {
            u8* o = cand[f].data();
            u64 score = 0;
            for (size_t i = 0; i < row_bytes; ++i) {
                int a = i >= size_t(bpp) ? cur[i - size_t(bpp)] : 0;
                int b = prior[i];
                int c = i >= size_t(bpp) ? prior[i - size_t(bpp)] : 0;
                int x = cur[i];
                u8 v;
                switch (f) {
                    case 0: v = u8(x); break;
                    case 1: v = u8(x - a); break;
                    case 2: v = u8(x - b); break;
                    case 3: v = u8(x - ((a + b) >> 1)); break;
                    default: v = u8(x - paeth(a, b, c)); break;
                }
                o[i] = v;
                score += v < 128 ? v : 256 - v;
            }
            if (score < best_score) {
                best_score = score;
                best = f;
            }
        }
        u8* dst = raw.data() + size_t(y) * (row_bytes + 1);
        dst[0] = u8(best);
        std::memcpy(dst + 1, cand[best].data(), row_bytes);
        std::swap(cur, prior);
    }

    Bytes png(kPngSig, kPngSig + 8);
    Bytes ihdr;
    put_be32(ihdr, u32(width));
    put_be32(ihdr, u32(height));
    ihdr.push_back(8);                // bit depth
    ihdr.push_back(opaque ? 2 : 6);   // colour type: RGB / RGBA
    ihdr.push_back(0);
    ihdr.push_back(0);
    ihdr.push_back(0);
    chunk(png, "IHDR", ihdr);
    Bytes z = zlib_compress(raw, level);
    constexpr size_t kIdatMax = 1u << 20;
    for (size_t off = 0; off < z.size(); off += kIdatMax)
        chunk(png, "IDAT", ByteSpan(z.data() + off, std::min(kIdatMax, z.size() - off)));
    chunk(png, "IEND", {});
    return png;
}

Error write_png(std::string_view path, const u8* rgba, int width, int height, int stride) {
    Bytes png = encode_png(rgba, width, height, stride);
    if (png.empty()) return {Errc::invalid_argument, "empty image"};
    return fs::write_file_atomic(path, ByteSpan(png));
}

std::optional<Image> decode_png(ByteSpan png) {
    if (png.size() < 8 || std::memcmp(png.data(), kPngSig, 8) != 0) return std::nullopt;
    size_t p = 8;
    u32 w = 0, h = 0;
    int ctype = -1;
    Bytes idat;
    bool have_ihdr = false, have_end = false;
    while (p + 12 <= png.size()) {
        u32 len = u32(png[p]) << 24 | u32(png[p + 1]) << 16 | u32(png[p + 2]) << 8 | u32(png[p + 3]);
        if (len > png.size() - p - 12) return std::nullopt;
        const u8* type = png.data() + p + 4;
        const u8* body = type + 4;
        u32 want = u32(body[len]) << 24 | u32(body[len + 1]) << 16 | u32(body[len + 2]) << 8 | u32(body[len + 3]);
        if (crc32(ByteSpan(type, len + 4)) != want) return std::nullopt;
        if (std::memcmp(type, "IHDR", 4) == 0) {
            if (len != 13 || have_ihdr) return std::nullopt;
            w = u32(body[0]) << 24 | u32(body[1]) << 16 | u32(body[2]) << 8 | u32(body[3]);
            h = u32(body[4]) << 24 | u32(body[5]) << 16 | u32(body[6]) << 8 | u32(body[7]);
            if (body[8] != 8 || body[10] != 0 || body[11] != 0 || body[12] != 0) return std::nullopt;
            ctype = body[9];
            if (ctype != 0 && ctype != 2 && ctype != 4 && ctype != 6) return std::nullopt;
            if (w == 0 || h == 0 || w > 32768 || h > 32768 || u64(w) * h > (u64(1) << 28)) return std::nullopt;
            have_ihdr = true;
        } else if (std::memcmp(type, "IDAT", 4) == 0) {
            if (!have_ihdr || idat.size() + len > (size_t(1) << 31)) return std::nullopt;
            idat.insert(idat.end(), body, body + len);
        } else if (std::memcmp(type, "IEND", 4) == 0) {
            have_end = true;
            break;
        } else if (!(type[0] & 0x20)) {
            return std::nullopt;  // unknown critical chunk
        }
        p += size_t(len) + 12;
    }
    if (!have_ihdr || !have_end) return std::nullopt;
    const int bpp = ctype == 0 ? 1 : ctype == 2 ? 3 : ctype == 4 ? 2 : 4;
    const size_t row_bytes = size_t(w) * size_t(bpp);
    const size_t expect = (row_bytes + 1) * h;
    auto raw = zlib_decompress(idat, expect);
    if (!raw || raw->size() != expect) return std::nullopt;
    Image img;
    img.width = int(w);
    img.height = int(h);
    img.rgba.resize(size_t(w) * h * 4);
    Bytes prior(row_bytes, 0), cur(row_bytes);
    for (u32 y = 0; y < h; ++y) {
        const u8* src = raw->data() + size_t(y) * (row_bytes + 1);
        u8 f = src[0];
        if (f > 4) return std::nullopt;
        for (size_t i = 0; i < row_bytes; ++i) {
            int a = i >= size_t(bpp) ? cur[i - size_t(bpp)] : 0;
            int b = prior[i];
            int c = i >= size_t(bpp) ? prior[i - size_t(bpp)] : 0;
            int x = src[1 + i];
            switch (f) {
                case 0: cur[i] = u8(x); break;
                case 1: cur[i] = u8(x + a); break;
                case 2: cur[i] = u8(x + b); break;
                case 3: cur[i] = u8(x + ((a + b) >> 1)); break;
                default: cur[i] = u8(x + paeth(a, b, c)); break;
            }
        }
        u8* dst = img.rgba.data() + size_t(y) * w * 4;
        for (u32 x = 0; x < w; ++x) {
            const u8* s = cur.data() + size_t(x) * size_t(bpp);
            u8* d = dst + size_t(x) * 4;
            switch (ctype) {
                case 0: d[0] = d[1] = d[2] = s[0]; d[3] = 255; break;
                case 2: d[0] = s[0]; d[1] = s[1]; d[2] = s[2]; d[3] = 255; break;
                case 4: d[0] = d[1] = d[2] = s[0]; d[3] = s[1]; break;
                default: std::memcpy(d, s, 4); break;
            }
        }
        std::swap(prior, cur);
    }
    return img;
}

}  // namespace mn::gfx
