#include "wire/mse.hpp"

#include <algorithm>
#include <cstring>
#include <format>

#include "base/byte_io.hpp"
#include "base/random.hpp"
#include "crypto/sha1.hpp"

namespace mn::wire::mse {

// ---- RC4 ------------------------------------------------------------------------

void Rc4::init(ByteSpan key) {
    for (int i = 0; i < 256; ++i) s_[i] = static_cast<u8>(i);
    if (!key.empty()) {
        u8 j = 0;
        for (size_t i = 0; i < 256; ++i) {
            j = static_cast<u8>(j + s_[i] + key[i % key.size()]);
            std::swap(s_[i], s_[j]);
        }
    }
    i_ = j_ = 0;
}

void Rc4::process(ByteSpan in, u8* out) {
    u8 i = i_, j = j_;
    for (size_t k = 0; k < in.size(); ++k) {
        i = static_cast<u8>(i + 1);
        u8 si = s_[i];
        j = static_cast<u8>(j + si);
        u8 sj = s_[j];
        s_[i] = sj;
        s_[j] = si;
        out[k] = static_cast<u8>(in[k] ^ s_[static_cast<u8>(si + sj)]);
    }
    i_ = i;
    j_ = j;
}

void Rc4::process(MutByteSpan data) { process(ByteSpan(data.data(), data.size()), data.data()); }

void Rc4::discard(size_t n) {
    u8 i = i_, j = j_;
    for (size_t k = 0; k < n; ++k) {
        i = static_cast<u8>(i + 1);
        u8 si = s_[i];
        j = static_cast<u8>(j + si);
        s_[i] = s_[j];
        s_[j] = si;
    }
    i_ = i;
    j_ = j;
}

// ---- 768-bit Montgomery arithmetic -------------------------------------------------

namespace {

constexpr size_t kLimbs = 24;  // 24 x 32 bits = 768
using Limbs = std::array<u32, kLimbs>;

// The MSE prime (768 bits).
constexpr char kPrimeHex[] =
    "FFFFFFFFFFFFFFFFC90FDAA22168C234C4C6628B80DC1CD129024E088A67CC74020BBEA63B139B22514A08798E3404DDEF9519B3CD3A431B"
    "302B0A6DF25F14374FE1356D6D51C245E485B576625E7EC6F44C42E9A63A36210000000000090563";
static_assert(sizeof(kPrimeHex) - 1 == 192, "MSE prime must be 768 bits");

constexpr u32 hexval(char c) {
    return c >= '0' && c <= '9' ? u32(c - '0') : c >= 'A' && c <= 'F' ? u32(c - 'A' + 10) : u32(c - 'a' + 10);
}

Limbs from_be(const u8* p) {  // 96 bytes
    Limbs r;
    for (size_t i = 0; i < kLimbs; ++i) r[i] = load_be32(p + dh_key_size - 4 * (i + 1));
    return r;
}
void to_be(const Limbs& a, u8* p) {
    for (size_t i = 0; i < kLimbs; ++i) store_be32(p + dh_key_size - 4 * (i + 1), a[i]);
}

// a < b (not secret-dependent uses only)
bool less(const Limbs& a, const Limbs& b) {
    for (size_t i = kLimbs; i-- > 0;)
        if (a[i] != b[i]) return a[i] < b[i];
    return false;
}

struct Mont {
    Limbs p{};
    u32 n0inv = 0;  // -p^-1 mod 2^32
    Limbs one{};    // R mod p
    Limbs r2{};     // R^2 mod p

    Mont() {
        for (size_t i = 0; i < kLimbs; ++i) {
            u32 v = 0;
            for (size_t k = 0; k < 8; ++k) v = (v << 4) | hexval(kPrimeHex[(kLimbs - 1 - i) * 8 + k]);
            p[i] = v;
        }
        u32 inv = p[0];  // correct to 3 bits for odd p; each Newton step doubles that
        for (int k = 0; k < 4; ++k) inv *= 2u - p[0] * inv;
        n0inv = 0u - inv;
        // R mod p = 2^768 - p (p has its top bit set, so R < 2p).
        u64 borrow = 0;
        for (size_t i = 0; i < kLimbs; ++i) {
            u64 s = u64{0} - p[i] - borrow;
            one[i] = static_cast<u32>(s);
            borrow = (s >> 63) & 1;
        }
        // R^2 mod p: double R mod p 768 times.
        r2 = one;
        for (int k = 0; k < 768; ++k) {
            u32 carry = r2[kLimbs - 1] >> 31;
            for (size_t i = kLimbs; i-- > 1;) r2[i] = (r2[i] << 1) | (r2[i - 1] >> 31);
            r2[0] <<= 1;
            if (carry || !less(r2, p)) {
                u64 b = 0;
                for (size_t i = 0; i < kLimbs; ++i) {
                    u64 s = u64{r2[i]} - p[i] - b;
                    r2[i] = static_cast<u32>(s);
                    b = (s >> 63) & 1;
                }
            }
        }
    }

    // out = a * b * R^-1 mod p (CIOS). Inputs < p. Constant time.
    void mul(const Limbs& a, const Limbs& b, Limbs& out) const {
        u32 t[kLimbs + 2] = {};
        for (size_t i = 0; i < kLimbs; ++i) {
            u64 c = 0;
            const u64 bi = b[i];
            for (size_t j = 0; j < kLimbs; ++j) {
                u64 s = a[j] * bi + t[j] + c;
                t[j] = static_cast<u32>(s);
                c = s >> 32;
            }
            u64 s = u64{t[kLimbs]} + c;
            t[kLimbs] = static_cast<u32>(s);
            t[kLimbs + 1] = static_cast<u32>(s >> 32);

            const u64 m = static_cast<u32>(t[0] * n0inv);
            s = m * p[0] + t[0];
            c = s >> 32;
            for (size_t j = 1; j < kLimbs; ++j) {
                s = m * p[j] + t[j] + c;
                t[j - 1] = static_cast<u32>(s);
                c = s >> 32;
            }
            s = u64{t[kLimbs]} + c;
            t[kLimbs - 1] = static_cast<u32>(s);
            t[kLimbs] = t[kLimbs + 1] + static_cast<u32>(s >> 32);
        }
        // Conditional subtraction of p, selected with a mask.
        u32 d[kLimbs];
        u64 borrow = 0;
        for (size_t j = 0; j < kLimbs; ++j) {
            u64 s = u64{t[j]} - p[j] - borrow;
            d[j] = static_cast<u32>(s);
            borrow = (s >> 63) & 1;
        }
        const u32 use_d = t[kLimbs] | static_cast<u32>(borrow ^ 1);  // t >= p
        const u32 mask = 0u - use_d;
        for (size_t j = 0; j < kLimbs; ++j) out[j] = (d[j] & mask) | (t[j] & ~mask);
    }

    // base^exp mod p, scanning exactly `bits` exponent bits (a multiple of 4) with a
    // fixed 4-bit window and masked table lookups.
    Limbs pow(const Limbs& base, const Limbs& exp, size_t bits) const {
        Limbs table[16];
        table[0] = one;
        mul(base, r2, table[1]);
        for (int k = 2; k < 16; ++k) mul(table[k - 1], table[1], table[k]);
        Limbs acc = one;
        Limbs sel;
        for (size_t w = bits / 4; w-- > 0;) {
            for (int k = 0; k < 4; ++k) mul(acc, acc, acc);
            const size_t bit = w * 4;
            const u32 win = (exp[bit / 32] >> (bit % 32)) & 0xF;
            sel.fill(0);
            for (u32 k = 0; k < 16; ++k) {
                const u32 diff = k ^ win;
                const u32 mask = ((diff | (0u - diff)) >> 31) - 1u;  // all-ones iff k == win
                for (size_t i = 0; i < kLimbs; ++i) sel[i] |= table[k][i] & mask;
            }
            mul(acc, sel, acc);
        }
        Limbs unit{};
        unit[0] = 1;
        Limbs r;
        mul(acc, unit, r);  // leave Montgomery form
        return r;
    }
};

const Mont& mont() {
    static const Mont m;
    return m;
}

void secure_wipe(void* p, size_t n) {
    volatile u8* v = static_cast<volatile u8*>(p);
    while (n--) *v++ = 0;
}

}  // namespace

// ---- Diffie-Hellman --------------------------------------------------------------

DhKey::DhKey() {
    u8 secret[20];
    random_bytes(secret);
    for (size_t i = 0; i < 5; ++i) x_[i] = load_be32(secret + 16 - 4 * i);
    secure_wipe(secret, sizeof(secret));
    x_bits_ = 160;
    compute_public();
}

DhKey DhKey::from_private(ByteSpan secret) {
    DhKey k{Tag{}};
    if (secret.size() > dh_key_size) secret = secret.last(dh_key_size);
    u8 buf[dh_key_size] = {};
    std::memcpy(buf + dh_key_size - secret.size(), secret.data(), secret.size());
    Limbs x = from_be(buf);
    std::copy(x.begin(), x.end(), k.x_.begin());
    k.x_bits_ = std::max<size_t>(4, (secret.size() * 8 + 3) / 4 * 4);
    secure_wipe(buf, sizeof(buf));
    k.compute_public();
    return k;
}

void DhKey::compute_public() {
    Limbs g{};
    g[0] = 2;
    Limbs x;
    std::copy(x_.begin(), x_.end(), x.begin());
    Limbs y = mont().pow(g, x, x_bits_);
    to_be(y, public_.data());
}

std::optional<DhPublic> DhKey::shared_secret(ByteSpan peer_public) const {
    if (peer_public.size() != dh_key_size) return std::nullopt;
    const Mont& m = mont();
    Limbs y = from_be(peer_public.data());
    // Reject y <= 1 and y >= p - 1.
    Limbs two{};
    two[0] = 2;
    Limbs pm1 = m.p;
    pm1[0] -= 1;  // p is odd, no borrow
    if (less(y, two) || !less(y, pm1)) return std::nullopt;
    Limbs x;
    std::copy(x_.begin(), x_.end(), x.begin());
    Limbs s = m.pow(y, x, x_bits_);
    DhPublic out;
    to_be(s, out.data());
    secure_wipe(x.data(), sizeof(x));
    return out;
}

// ---- handshake helpers -----------------------------------------------------------

namespace {

Hash20 hash2(std::string_view tag, ByteSpan a) { return crypto::sha1({as_bytes(tag), a}); }
Hash20 hash3(std::string_view tag, ByteSpan a, ByteSpan b) { return crypto::sha1({as_bytes(tag), a, b}); }

size_t random_pad_len(size_t max) {
    max = std::min(max, max_pad);
    return max == 0 ? 0 : static_cast<size_t>(random_range(0, max));
}

void append_random(Bytes& out, size_t n) {
    size_t old = out.size();
    out.resize(old + n);
    if (n) random_bytes(MutByteSpan(out.data() + old, n));
}

// Search `needle` in `hay` at start positions [from, max_start]; returns the
// position or npos. Updates `from` to the next unscanned start position.
size_t sync_search(ByteSpan hay, ByteSpan needle, size_t max_start, size_t& from) {
    if (hay.size() < needle.size()) return SIZE_MAX;
    size_t last = std::min(max_start, hay.size() - needle.size());
    for (size_t q = from; q <= last; ++q)
        if (std::memcmp(hay.data() + q, needle.data(), needle.size()) == 0) return q;
    from = last + 1;
    return SIZE_MAX;
}

}  // namespace

Hash20 req2_hash(const Hash20& info_hash) { return hash2("req2", info_hash.span()); }

const char* policy_name(Policy p) {
    switch (p) {
        case Policy::disabled: return "disabled";
        case Policy::prefer: return "prefer";
        case Policy::forced: return "forced";
    }
    return "?";
}

Incoming classify_incoming(ByteSpan first) {
    static constexpr u8 hs[20] = {19, 'B', 'i', 't', 'T', 'o', 'r', 'r', 'e', 'n',
                                  't', ' ', 'p', 'r', 'o', 't', 'o', 'c', 'o', 'l'};
    size_t n = std::min<size_t>(first.size(), 20);
    if (n == 0) return Incoming::need_more;
    if (std::memcmp(first.data(), hs, n) != 0) return Incoming::encrypted;
    return n < 20 ? Incoming::need_more : Incoming::plaintext;
}

Status Handshaker::fail(std::string why) {
    status_ = Status::failed;
    error_ = Error(Errc::protocol_error, "MSE: " + std::move(why));
    buf_.clear();
    rd_ = 0;
    secure_wipe(secret_.data(), secret_.size());
    return status_;
}

void Handshaker::append(ByteSpan in) {
    total_in_ += in.size();
    if (rd_ > 0 && rd_ == buf_.size()) {
        buf_.clear();
        rd_ = 0;
    } else if (rd_ > 4096 && rd_ * 2 > buf_.size()) {
        buf_.erase(buf_.begin(), buf_.begin() + static_cast<std::ptrdiff_t>(rd_));
        rd_ = 0;
    }
    buf_.insert(buf_.end(), in.begin(), in.end());
}

void Handshaker::consume(size_t n) { rd_ += n; }

void Handshaker::derive(const DhPublic& s, const Hash20& skey, bool initiator) {
    Hash20 ka = hash3("keyA", ByteSpan(s.data(), s.size()), skey.span());
    Hash20 kb = hash3("keyB", ByteSpan(s.data(), s.size()), skey.span());
    enc_.init((initiator ? ka : kb).span());
    dec_.init((initiator ? kb : ka).span());
    enc_.discard(1024);
    dec_.discard(1024);
    secure_wipe(ka.data(), ka.size());
    secure_wipe(kb.data(), kb.size());
}

void Handshaker::finish(ByteSpan rest) {
    size_t old = payload_.size();
    payload_.insert(payload_.end(), rest.begin(), rest.end());
    if (method_ == Method::rc4) dec_.process(MutByteSpan(payload_.data() + old, rest.size()));
    buf_.clear();
    buf_.shrink_to_fit();
    rd_ = 0;
    secure_wipe(secret_.data(), secret_.size());
    status_ = Status::done;
}

// ---- Initiator ---------------------------------------------------------------------

Initiator::Initiator(const Hash20& skey, ByteSpan initial_payload, Options opts) : skey_(skey) {
    opts_ = opts;
    ia_.assign(initial_payload.begin(), initial_payload.end());
    provide_ = opts.policy == Policy::forced ? crypto_rc4 : (crypto_rc4 | crypto_plaintext);
}

void Initiator::start(Bytes& out) {
    if (st_ != St::idle || status_ != Status::in_progress) return;
    if (opts_.policy == Policy::disabled) {
        fail("encryption is disabled");
        return;
    }
    if (ia_.size() > 0xFFFF) {
        fail("initial payload larger than 65535 bytes");
        return;
    }
    const DhPublic& y = key_.public_key();
    out.insert(out.end(), y.begin(), y.end());
    append_random(out, random_pad_len(opts_.max_pad_ab));
    st_ = St::wait_yb;
}

Status Initiator::on_data(ByteSpan in, Bytes& out) {
    if (status_ != Status::in_progress) return status_;
    if (st_ == St::idle) return fail("data received before the handshake was started");
    append(in);
    for (;;) {
        ByteSpan p = pending();
        switch (st_) {
            case St::idle: return status_;
            case St::wait_yb: {
                if (p.size() < dh_key_size) return status_;
                auto s = key_.shared_secret(p.first(dh_key_size));
                if (!s) return fail("peer sent an invalid Diffie-Hellman key");
                consume(dh_key_size);
                secret_ = *s;
                ByteSpan S(secret_.data(), secret_.size());
                derive(secret_, skey_, true);
                Rc4 probe = dec_;  // ENCRYPT(VC) as the responder will send it
                std::array<u8, 8> zeros{};
                probe.process(ByteSpan(zeros.data(), 8), vc_enc_.data());

                Hash20 req1 = hash2("req1", S);
                Hash20 req23 = hash2("req2", skey_.span()) ^ hash2("req3", S);
                out.insert(out.end(), req1.bytes.begin(), req1.bytes.end());
                out.insert(out.end(), req23.bytes.begin(), req23.bytes.end());
                size_t pad_c = std::min(opts_.pad_cd, max_pad);
                size_t start = out.size();
                out.resize(start + 8 + 4 + 2 + pad_c + 2);
                u8* w = out.data() + start;
                std::memset(w, 0, 8 + 4 + 2 + pad_c + 2);
                store_be32(w + 8, provide_);
                store_be16(w + 12, static_cast<u16>(pad_c));
                store_be16(w + 14 + pad_c, static_cast<u16>(ia_.size()));
                out.insert(out.end(), ia_.begin(), ia_.end());
                enc_.process(MutByteSpan(out.data() + start, out.size() - start));
                std::fill(ia_.begin(), ia_.end(), u8{0});
                ia_.clear();
                st_ = St::sync_vc;
                scan_from_ = 0;
                continue;
            }
            case St::sync_vc: {
                size_t q = sync_search(p, ByteSpan(vc_enc_.data(), 8), max_pad, scan_from_);
                if (q == SIZE_MAX) {
                    if (p.size() >= max_pad + 8)
                        return fail("could not find the encrypted verification constant within 616 bytes");
                    return status_;
                }
                dec_.discard(8);
                consume(q + 8);
                st_ = St::read_select;
                continue;
            }
            case St::read_select: {
                if (p.size() < 6) return status_;
                u8 h[6];
                dec_.process(p.first(6), h);
                consume(6);
                select_ = load_be32(h);
                pad_d_ = load_be16(h + 4);
                if (pad_d_ > max_pad) return fail(std::format("PadD length {} exceeds 512", pad_d_));
                if ((select_ != crypto_plaintext && select_ != crypto_rc4) || !(select_ & provide_))
                    return fail(std::format("peer selected crypto method {:#x}, we offered {:#x}", select_, provide_));
                method_ = select_ == crypto_rc4 ? Method::rc4 : Method::plaintext;
                st_ = St::read_pad_d;
                continue;
            }
            case St::read_pad_d: {
                if (p.size() < pad_d_) return status_;
                dec_.discard(pad_d_);
                consume(pad_d_);
                finish(pending());
                return status_;
            }
        }
    }
}

// ---- Responder --------------------------------------------------------------------------

Responder::Responder(Lookup lookup, Options opts) : lookup_(std::move(lookup)) { opts_ = opts; }

Status Responder::on_data(ByteSpan in, Bytes& out) {
    if (status_ != Status::in_progress) return status_;
    if (opts_.policy == Policy::disabled) return fail("encryption is disabled");
    append(in);
    for (;;) {
        ByteSpan p = pending();
        switch (st_) {
            case St::wait_ya: {
                if (p.size() < dh_key_size) return status_;
                auto s = key_.shared_secret(p.first(dh_key_size));
                if (!s) return fail("peer sent an invalid Diffie-Hellman key");
                consume(dh_key_size);
                secret_ = *s;
                req1_ = hash2("req1", ByteSpan(secret_.data(), secret_.size()));
                const DhPublic& y = key_.public_key();
                out.insert(out.end(), y.begin(), y.end());
                append_random(out, random_pad_len(opts_.max_pad_ab));
                st_ = St::sync_req1;
                scan_from_ = 0;
                continue;
            }
            case St::sync_req1: {
                size_t q = sync_search(p, req1_.span(), max_pad, scan_from_);
                if (q == SIZE_MAX) {
                    if (p.size() >= max_pad + 20)
                        return fail("could not find HASH('req1', S) within 628 bytes");
                    return status_;
                }
                consume(q + 20);
                st_ = St::read_req23;
                continue;
            }
            case St::read_req23: {
                if (p.size() < 20) return status_;
                ByteSpan S(secret_.data(), secret_.size());
                Hash20 req2 = Hash20::from_span(p.first(20)) ^ hash2("req3", S);
                consume(20);
                std::optional<Hash20> sk = lookup_ ? lookup_(req2) : std::nullopt;
                if (!sk) return fail("peer asked for a torrent we don't have");
                skey_ = *sk;
                derive(secret_, skey_, false);
                st_ = St::read_vc;
                continue;
            }
            case St::read_vc: {
                if (p.size() < 14) return status_;
                u8 h[14];
                dec_.process(p.first(14), h);
                consume(14);
                for (int i = 0; i < 8; ++i)
                    if (h[i] != 0) return fail("bad verification constant (wrong key)");
                provide_ = load_be32(h + 8);
                pad_c_ = load_be16(h + 12);
                if (pad_c_ > max_pad) return fail(std::format("PadC length {} exceeds 512", pad_c_));
                st_ = St::read_pad_c;
                continue;
            }
            case St::read_pad_c: {
                if (p.size() < size_t{pad_c_} + 2) return status_;
                dec_.discard(pad_c_);
                u8 h[2];
                dec_.process(p.subspan(pad_c_, 2), h);
                consume(size_t{pad_c_} + 2);
                ia_len_ = load_be16(h);
                st_ = St::read_ia;
                continue;
            }
            case St::read_ia: {
                if (p.size() < ia_len_) return status_;
                size_t old = payload_.size();
                payload_.insert(payload_.end(), p.begin(), p.begin() + ia_len_);
                dec_.process(MutByteSpan(payload_.data() + old, ia_len_));
                consume(ia_len_);

                u32 allowed = opts_.policy == Policy::forced ? crypto_rc4 : (crypto_rc4 | crypto_plaintext);
                u32 common = provide_ & allowed;
                if (common == 0)
                    return fail(std::format("no common crypto method (peer offers {:#x})", provide_));
                u32 select = common == (crypto_rc4 | crypto_plaintext)
                                 ? (opts_.prefer_rc4 ? crypto_rc4 : crypto_plaintext)
                                 : common;
                method_ = select == crypto_rc4 ? Method::rc4 : Method::plaintext;

                size_t pad_d = std::min(opts_.pad_cd, max_pad);
                size_t start = out.size();
                out.resize(start + 8 + 4 + 2 + pad_d);
                u8* w = out.data() + start;
                std::memset(w, 0, 8 + 4 + 2 + pad_d);
                store_be32(w + 8, select);
                store_be16(w + 12, static_cast<u16>(pad_d));
                enc_.process(MutByteSpan(w, 8 + 4 + 2 + pad_d));
                finish(pending());
                return status_;
            }
        }
    }
}

}  // namespace mn::wire::mse
