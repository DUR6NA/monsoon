#include "crypto/sha1.hpp"

#include <algorithm>
#include <cstring>

#include "base/byte_io.hpp"
#include "crypto/sha_dispatch.hpp"

namespace mn::crypto {

namespace detail {

static inline u32 rol(u32 x, int n) { return (x << n) | (x >> (32 - n)); }

void sha1_blocks_portable(u32 st[5], const u8* p, size_t nblocks) {
    for (size_t blk = 0; blk < nblocks; ++blk, p += 64) {
        u32 w[80];
        for (int i = 0; i < 16; ++i) w[i] = load_be32(p + 4 * i);
        for (int i = 16; i < 80; ++i) w[i] = rol(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
        u32 a = st[0], b = st[1], c = st[2], d = st[3], e = st[4];
        for (int i = 0; i < 80; ++i) {
            u32 f, k;
            if (i < 20) { f = (b & c) | (~b & d); k = 0x5A827999; }
            else if (i < 40) { f = b ^ c ^ d; k = 0x6ED9EBA1; }
            else if (i < 60) { f = (b & c) | (b & d) | (c & d); k = 0x8F1BBCDC; }
            else { f = b ^ c ^ d; k = 0xCA62C1D6; }
            u32 t = rol(a, 5) + f + e + k + w[i];
            e = d;
            d = c;
            c = rol(b, 30);
            b = a;
            a = t;
        }
        st[0] += a;
        st[1] += b;
        st[2] += c;
        st[3] += d;
        st[4] += e;
    }
}

}  // namespace detail

Sha1::Sha1() { reset(); }

void Sha1::reset() {
    h_[0] = 0x67452301;
    h_[1] = 0xEFCDAB89;
    h_[2] = 0x98BADCFE;
    h_[3] = 0x10325476;
    h_[4] = 0xC3D2E1F0;
    buf_len_ = 0;
    total_ = 0;
}

void Sha1::update(ByteSpan data) {
    const u8* p = data.data();
    size_t n = data.size();
    total_ += n;
    auto blocks = detail::sha_impl().sha1;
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

Hash20 Sha1::finish() {
    u64 bits = total_ * 8;
    u8 pad[72] = {0x80};
    size_t padlen = (buf_len_ < 56) ? 56 - buf_len_ : 120 - buf_len_;
    u8 len[8];
    store_be64(len, bits);
    update({pad, padlen});
    update({len, 8});
    Hash20 out;
    for (int i = 0; i < 5; ++i) store_be32(out.data() + 4 * i, h_[i]);
    return out;
}

Hash20 sha1(ByteSpan data) {
    Sha1 h;
    h.update(data);
    return h.finish();
}

Hash20 sha1(std::initializer_list<ByteSpan> parts) {
    Sha1 h;
    for (auto p : parts) h.update(p);
    return h.finish();
}

const char* sha1_impl_name() { return detail::sha_impl().sha1_name; }

}  // namespace mn::crypto
