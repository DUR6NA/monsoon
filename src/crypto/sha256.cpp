#include "crypto/sha256.hpp"

#include <algorithm>
#include <cstring>

#include "base/byte_io.hpp"
#include "crypto/sha_dispatch.hpp"

namespace mn::crypto {

namespace detail {

static constexpr u32 K[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};

static inline u32 ror(u32 x, int n) { return (x >> n) | (x << (32 - n)); }

void sha256_blocks_portable(u32 st[8], const u8* p, size_t nblocks) {
    for (size_t blk = 0; blk < nblocks; ++blk, p += 64) {
        u32 w[64];
        for (int i = 0; i < 16; ++i) w[i] = load_be32(p + 4 * i);
        for (int i = 16; i < 64; ++i) {
            u32 s0 = ror(w[i - 15], 7) ^ ror(w[i - 15], 18) ^ (w[i - 15] >> 3);
            u32 s1 = ror(w[i - 2], 17) ^ ror(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        u32 a = st[0], b = st[1], c = st[2], d = st[3], e = st[4], f = st[5], g = st[6], h = st[7];
        for (int i = 0; i < 64; ++i) {
            u32 S1 = ror(e, 6) ^ ror(e, 11) ^ ror(e, 25);
            u32 ch = (e & f) ^ (~e & g);
            u32 t1 = h + S1 + ch + K[i] + w[i];
            u32 S0 = ror(a, 2) ^ ror(a, 13) ^ ror(a, 22);
            u32 maj = (a & b) ^ (a & c) ^ (b & c);
            u32 t2 = S0 + maj;
            h = g;
            g = f;
            f = e;
            e = d + t1;
            d = c;
            c = b;
            b = a;
            a = t1 + t2;
        }
        st[0] += a;
        st[1] += b;
        st[2] += c;
        st[3] += d;
        st[4] += e;
        st[5] += f;
        st[6] += g;
        st[7] += h;
    }
}

}  // namespace detail

Sha256::Sha256() { reset(); }

void Sha256::reset() {
    static constexpr u32 iv[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                                  0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    std::memcpy(h_, iv, sizeof(iv));
    buf_len_ = 0;
    total_ = 0;
}

void Sha256::update(ByteSpan data) {
    const u8* p = data.data();
    size_t n = data.size();
    total_ += n;
    auto blocks = detail::sha_impl().sha256;
    if (buf_len_) {
        size_t take = std::min(n, 64 - buf_len_);
        std::memcpy(buf_ + buf_len_, p, take);
        buf_len_ += take;
        p += take;
        n -= take;
        if (buf_len_ == 64) {
            blocks(h_, buf_, 1);
            buf_len_ = 0;
        }
    }
    if (n >= 64) {
        size_t nb = n / 64;
        blocks(h_, p, nb);
        p += nb * 64;
        n -= nb * 64;
    }
    if (n) {
        std::memcpy(buf_, p, n);
        buf_len_ = n;
    }
}

Hash32 Sha256::finish() {
    u64 bits = total_ * 8;
    u8 pad[72] = {0x80};
    size_t padlen = (buf_len_ < 56) ? 56 - buf_len_ : 120 - buf_len_;
    u8 len[8];
    store_be64(len, bits);
    update({pad, padlen});
    update({len, 8});
    Hash32 out;
    for (int i = 0; i < 8; ++i) store_be32(out.data() + 4 * i, h_[i]);
    return out;
}

Hash32 sha256(ByteSpan data) {
    Sha256 h;
    h.update(data);
    return h.finish();
}

Hash32 sha256(std::initializer_list<ByteSpan> parts) {
    Sha256 h;
    for (auto p : parts) h.update(p);
    return h.finish();
}

const char* sha256_impl_name() { return detail::sha_impl().sha256_name; }

}  // namespace mn::crypto
