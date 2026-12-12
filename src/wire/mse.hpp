// Message Stream Encryption / Protocol Encryption (MSE/PE), the obfuscated
// BitTorrent handshake used by libtorrent, Transmission, uTorrent and Vuze.
// Spec: https://wiki.vuze.com/w/Message_Stream_Encryption
//
//   1 A->B: Ya, PadA
//   2 B->A: Yb, PadB
//   3 A->B: HASH('req1', S), HASH('req2', SKEY) ^ HASH('req3', S),
//           ENCRYPT(VC, crypto_provide, len(PadC), PadC, len(IA)), ENCRYPT(IA)
//   4 B->A: ENCRYPT(VC, crypto_select, len(PadD), PadD), ENCRYPT2(payload)
//   5 A->B: ENCRYPT2(payload)
//
// 768-bit Diffie-Hellman (G = 2, the MSE prime), RC4 with the first 1024 bytes of
// keystream dropped, keys HASH('keyA'|'keyB', S, SKEY) where SKEY is the info hash.
//
// Sans-IO: the state machines consume received bytes and append bytes to send to
// an output buffer. They never touch sockets or clocks (the engine enforces the
// handshake timeout).
#pragma once

#include <array>
#include <functional>
#include <optional>
#include <string>

#include "base/error.hpp"
#include "base/hash.hpp"
#include "base/types.hpp"

namespace mn::wire::mse {

// Session-wide policy.
enum class Policy : u8 {
    disabled,  // never use MSE: plaintext out, encrypted incoming connections rejected
    prefer,    // try MSE first on outgoing connections, accept both kinds incoming
    forced,    // MSE with RC4 only; plaintext connections and plaintext selection rejected
};

// crypto_provide / crypto_select bits.
inline constexpr u32 crypto_plaintext = 0x01;
inline constexpr u32 crypto_rc4 = 0x02;

enum class Method : u8 { plaintext, rc4 };

inline constexpr size_t dh_key_size = 96;   // 768 bits
inline constexpr size_t max_pad = 512;
inline constexpr size_t responder_sync_limit = 96 + 512 + 20;  // HASH('req1', S) must end within 628 bytes
inline constexpr size_t initiator_sync_limit = 96 + 512 + 8;   // ENCRYPT(VC) must end within 616 bytes

// ---- RC4 ------------------------------------------------------------------------
class Rc4 {
public:
    Rc4() = default;
    explicit Rc4(ByteSpan key) { init(key); }
    void init(ByteSpan key);
    void discard(size_t n);
    void process(MutByteSpan data);  // in place
    void process(ByteSpan in, u8* out);

private:
    u8 s_[256]{};
    u8 i_ = 0, j_ = 0;
};

// ---- Diffie-Hellman -------------------------------------------------------------
using DhPublic = std::array<u8, dh_key_size>;

// An ephemeral key pair. The private exponent is 160 bits from the OS CSPRNG (the
// spec's recommendation); exponentiation is constant-time (fixed window, masked
// table lookups, Montgomery multiplication without data-dependent branches).
class DhKey {
public:
    DhKey();                                     // random private key
    static DhKey from_private(ByteSpan secret);  // big-endian, at most 96 bytes (tests)
    const DhPublic& public_key() const { return public_; }
    // S = peer_public ^ x mod P as 96 big-endian bytes. nullopt if the peer's key is
    // not in [2, P-2] (degenerate keys would make S predictable).
    std::optional<DhPublic> shared_secret(ByteSpan peer_public) const;

private:
    struct Tag {};
    explicit DhKey(Tag) {}
    void compute_public();
    std::array<u32, 24> x_{};  // private exponent, little-endian limbs
    size_t x_bits_ = 160;
    DhPublic public_{};
};

// ---- handshake state machines ---------------------------------------------------
struct Options {
    Policy policy = Policy::prefer;
    // Responder: when the initiator offers both, pick RC4 (true) or plaintext.
    bool prefer_rc4 = true;
    // Random PadA/PadB length is uniform in [0, max_pad_ab] (clamped to 512).
    size_t max_pad_ab = max_pad;
    // PadC/PadD length we send (zero bytes; the spec says current versions use 0).
    size_t pad_cd = 0;
};

enum class Status : u8 { in_progress, done, failed };

// Common result of a finished handshake.
class Handshaker {
public:
    Status status() const { return status_; }
    const Error& error() const { return error_; }
    // Valid once done.
    Method method() const { return method_; }
    // RC4 states for the payload stream. Only meaningful for Method::rc4: encrypt
    // every byte sent after the handshake with encryptor(), decrypt every byte
    // received with decryptor().
    Rc4& encryptor() { return enc_; }
    Rc4& decryptor() { return dec_; }
    // Plaintext payload already received (decrypted if RC4): for the responder this
    // starts with the initiator's IA. Feed it to the wire parser, then clear it.
    Bytes& payload() { return payload_; }

protected:
    Status fail(std::string why);
    void finish(ByteSpan rest);
    void consume(size_t n);
    ByteSpan pending() const { return {buf_.data() + rd_, buf_.size() - rd_}; }
    void append(ByteSpan in);
    void derive(const DhPublic& s, const Hash20& skey, bool initiator);

    Options opts_;
    Status status_ = Status::in_progress;
    Error error_;
    Method method_ = Method::rc4;
    Rc4 enc_, dec_;
    Bytes payload_;
    Bytes buf_;
    size_t rd_ = 0;
    size_t total_in_ = 0;  // bytes received since the start of the connection
    DhKey key_;
    DhPublic secret_{};
};

// Outgoing connection.
class Initiator : public Handshaker {
public:
    // `skey` = info hash (v1, or truncated v2) of the torrent we connect for.
    // `initial_payload` (IA) is sent encrypted inside step 3 - normally our 68-byte
    // BitTorrent handshake. At most 65535 bytes.
    Initiator(const Hash20& skey, ByteSpan initial_payload, Options opts = {});
    // Appends step 1 (Ya, PadA). Call once, right after connecting.
    void start(Bytes& out);
    // Consume received bytes, appending anything to send to `out`.
    Status on_data(ByteSpan in, Bytes& out);

private:
    enum class St : u8 { idle, wait_yb, sync_vc, read_select, read_pad_d };
    St st_ = St::idle;
    Hash20 skey_;
    Bytes ia_;
    u32 provide_ = 0;
    u32 select_ = 0;
    u16 pad_d_ = 0;
    std::array<u8, 8> vc_enc_{};
    size_t scan_from_ = 0;  // next sync candidate position (absolute stream offset)
};

// Incoming connection.
class Responder : public Handshaker {
public:
    // Given HASH('req2', SKEY), return the info hash (SKEY) of the torrent it
    // identifies, or nullopt if we don't serve it. Called at most once, from
    // inside on_data().
    using Lookup = std::function<std::optional<Hash20>(const Hash20& req2)>;
    explicit Responder(Lookup lookup, Options opts = {});
    Status on_data(ByteSpan in, Bytes& out);
    // The torrent the initiator asked for (valid once its hash was matched).
    const Hash20& info_hash() const { return skey_; }

private:
    enum class St : u8 { wait_ya, sync_req1, read_req23, read_vc, read_pad_c, read_ia };
    St st_ = St::wait_ya;
    Lookup lookup_;
    Hash20 skey_;
    Hash20 req1_;
    u32 provide_ = 0;
    u16 pad_c_ = 0;
    u16 ia_len_ = 0;
    size_t scan_from_ = 0;
};

// Helper for the engine: HASH('req2', info_hash), the key Responder::Lookup receives.
Hash20 req2_hash(const Hash20& info_hash);

// Classify the first bytes of an incoming TCP connection.
enum class Incoming : u8 { need_more, plaintext, encrypted };
Incoming classify_incoming(ByteSpan first_bytes);

const char* policy_name(Policy p);

}  // namespace mn::wire::mse
