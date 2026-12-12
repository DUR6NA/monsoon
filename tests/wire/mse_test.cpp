#include <cstring>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "base/encoding.hpp"
#include "base/random.hpp"
#include "base/test.hpp"
#include "crypto/sha1.hpp"
#include "wire/messages.hpp"
#include "wire/mse.hpp"

using namespace mn;
using namespace mn::wire;
using namespace mn::wire::mse;

namespace {

Bytes unhex(std::string_view s) {
    std::string clean;
    for (char c : s)
        if (c != ' ') clean.push_back(c);
    auto b = hex_decode(clean);
    REQUIRE(b.has_value());
    return *b;
}

Hash20 torrent_hash(int i) { return crypto::sha1("torrent-" + std::to_string(i)); }

Bytes bt_handshake(const Hash20& ih) {
    Handshake hs;
    hs.info_hash = ih;
    hs.set_extensions(true);
    std::memcpy(hs.peer_id.bytes.data(), "-MN0100-123456789012", 20);
    Bytes b;
    encode_handshake(b, hs);
    return b;
}

struct Outcome {
    Status i_status = Status::in_progress;
    Status r_status = Status::in_progress;
    Bytes i_received;  // plaintext the initiator ended up with
    Bytes r_received;  // plaintext the responder ended up with
    Method i_method = Method::rc4;
    Method r_method = Method::rc4;
    Hash20 r_hash;
};

// Runs both state machines against each other over an in-memory "socket" with
// random chunking. Once a side is done it sends `app` (its first payload bytes),
// encrypted if RC4 was selected, exactly like the engine would.
Outcome run(Initiator& I, Responder& R, size_t max_chunk, std::string_view i_app, std::string_view r_app) {
    Outcome o;
    Bytes to_r, to_i;
    size_t ir = 0, ri = 0;
    I.start(to_r);
    bool i_sent = false, r_sent = false;
    auto deliver = [&](Handshaker& side, bool is_init, Bytes& in, size_t& pos, Bytes& reply, Bytes& received) {
        size_t n = std::min<size_t>(in.size() - pos, random_range(1, max_chunk));
        ByteSpan chunk(in.data() + pos, n);
        pos += n;
        if (side.status() == Status::in_progress) {
            Status s = is_init ? static_cast<Initiator&>(side).on_data(chunk, reply)
                               : static_cast<Responder&>(side).on_data(chunk, reply);
            if (s == Status::done) {
                received.insert(received.end(), side.payload().begin(), side.payload().end());
                side.payload().clear();
            }
        } else if (side.status() == Status::done) {
            Bytes plain(chunk.begin(), chunk.end());
            if (side.method() == Method::rc4) side.decryptor().process(plain);
            received.insert(received.end(), plain.begin(), plain.end());
        }
    };
    auto send_app = [&](Handshaker& side, std::string_view app, Bytes& wire) {
        Bytes b = to_bytes(app);
        if (side.method() == Method::rc4) side.encryptor().process(b);
        wire.insert(wire.end(), b.begin(), b.end());
    };
    for (int iter = 0; iter < 1000000; ++iter) {
        bool progressed = false;
        if (ir < to_r.size() && R.status() != Status::failed) {
            deliver(R, false, to_r, ir, to_i, o.r_received);
            progressed = true;
        }
        if (!r_sent && R.status() == Status::done) {
            send_app(R, r_app, to_i);
            r_sent = true;
        }
        if (ri < to_i.size() && I.status() != Status::failed) {
            deliver(I, true, to_i, ri, to_r, o.i_received);
            progressed = true;
        }
        if (!i_sent && I.status() == Status::done) {
            send_app(I, i_app, to_r);
            i_sent = true;
        }
        if (!progressed) break;
    }
    o.i_status = I.status();
    o.r_status = R.status();
    if (o.i_status == Status::done) o.i_method = I.method();
    if (o.r_status == Status::done) {
        o.r_method = R.method();
        o.r_hash = R.info_hash();
    }
    return o;
}

Responder::Lookup lookup_for(int num_torrents) {
    auto table = std::make_shared<std::map<Hash20, Hash20>>();
    for (int i = 0; i < num_torrents; ++i) (*table)[req2_hash(torrent_hash(i))] = torrent_hash(i);
    return [table](const Hash20& req2) -> std::optional<Hash20> {
        auto it = table->find(req2);
        if (it == table->end()) return std::nullopt;
        return it->second;
    };
}

}  // namespace

TEST(mse_rc4_rfc6229_vectors) {
    struct Vec {
        const char* key;
        size_t offset;
        const char* stream;
    };
    const Vec vecs[] = {
        {"0102030405", 0, "b2396305f03dc027ccc3524a0a1118a8"},
        {"0102030405", 16, "6982944f18fc82d589c403a47a0d0919"},
        {"0102030405", 240, "28cb1132c96ce286421dcaadb8b69eae"},
        {"0102030405", 256, "1cfcf62b03eddb641d77dfcf7f8d8c93"},
        {"0102030405", 1008, "45129048e6a0ed0b56b490338f078da5"},
        {"0102030405", 1024, "30abbcc7c20b01609f23ee2d5f6bb7df"},
        {"0102030405060708090a0b0c0d0e0f10", 0, "9ac7cc9a609d1ef7b2932899cde41b97"},
        {"0102030405060708090a0b0c0d0e0f10", 16, "5248c4959014126a6e8a84f11d1a9e1c"},
        {"0102030405060708090a0b0c0d0e0f10", 240, "065902e4b620f6cc36c8589f66432f2b"},
        {"0102030405060708090a0b0c0d0e0f10", 256, "d39d566bc6bce3010768151549f3873f"},
        {"0102030405060708090a0b0c0d0e0f10", 1008, "e7a72574f8782ae26aabcf9ebcd66065"},
        {"0102030405060708090a0b0c0d0e0f10", 1024, "bdf0324e6083dcc6d3cedd3ca8c53c16"},
    };
    for (const Vec& v : vecs) {
        Bytes key = unhex(v.key);
        Rc4 a(key);
        a.discard(v.offset);
        Bytes ks(16, 0);
        a.process(ks);
        CHECK_EQ(hex_encode(ks), std::string(v.stream));
        // Same result when the keystream is consumed through process() in odd chunks.
        Rc4 b(key);
        Bytes skip(v.offset, 0);
        for (size_t pos = 0; pos < skip.size();) {
            size_t n = std::min<size_t>(skip.size() - pos, 7);
            b.process(MutByteSpan(skip.data() + pos, n));
            pos += n;
        }
        Bytes ks2(16, 0);
        b.process(ks2);
        CHECK(ks2 == ks);
    }
    // Encrypt/decrypt symmetry.
    Bytes key = unhex("00112233445566778899aabbccddeeff00112233");
    Rc4 e(key), d(key);
    Bytes msg = to_bytes("The quick brown fox jumps over the lazy dog");
    Bytes c = msg;
    e.process(c);
    CHECK(c != msg);
    d.process(c);
    CHECK(c == msg);
}

TEST(mse_dh_known_answers) {
    // Reference values computed with Python's pow(2, x, P) / pow(y, x, P).
    Bytes xa = unhex("0123456789abcdef0123456789abcdef01234567");
    Bytes xb = unhex("fedcba9876543210fedcba9876543210fedcba98");
    DhKey a = DhKey::from_private(xa);
    DhKey b = DhKey::from_private(xb);
    CHECK_EQ(hex_encode(a.public_key()),
             std::string("6fd4bc7aa649593205ec30348a3ccc737b61fa01e9e1762c2c53eb69033afecbdf7c13b8ac3643af78d0760b0f42db00"
                         "9f2b96c970f009d060faf617f117d0f1c221cea0561b9a86e852fc70a6f09ad0f82378603aa5e56b811deb3f534bf276"));
    CHECK_EQ(hex_encode(b.public_key()),
             std::string("e2666b9cffca63998c8e806db50c47ac12512b327c5ec48d62e0a43c2961afcf136e7219fe2ec51e656b2f01ed089dd8"
                         "cc53c78e7d650df59a752131bcf8ffff122144bf10c6269b47886d6af58389223c66153ebb5e3dc18ea849ceb60ac18e"));
    auto sa = a.shared_secret(b.public_key());
    auto sb = b.shared_secret(a.public_key());
    REQUIRE(sa && sb);
    CHECK(*sa == *sb);
    CHECK_EQ(hex_encode(*sa),
             std::string("0bf59f468e43b9f22a5fd0ccbc9bd7825a7495f6e670c31533db364b536ee297a737d565ff7829d4c397de16aec19f89"
                         "3e3d28eaa14eaf7e17e1026697089fdff81c7dc7e4c65e6211443d9dd3e5d8b0c0e8b2888af39637af18a75cc1b17685"));
    // Full-width (768-bit) exponent.
    Bytes xc(96, 0xAB);
    DhKey c2 = DhKey::from_private(xc);
    CHECK_EQ(hex_encode(c2.public_key()),
             std::string("9ee38c445d126fa781c216f28dcc6b2b792101430ade9417269b7e7a64ad21be2ebd5507ce58f91aa70b3a0d419aeac2"
                         "ff12e6835dbe3af4974c0a6d5f4a81a9bd83854b082647fe9be580bc21d76ef22d8079e34d86822a25c8d9f45b6e548e"));
    // x = 1 -> Y = G = 2
    u8 one = 1;
    DhKey k1 = DhKey::from_private(ByteSpan(&one, 1));
    DhPublic two{};
    two[95] = 2;
    CHECK(k1.public_key() == two);
}

TEST(mse_dh_random_agreement_and_validation) {
    for (int i = 0; i < 5; ++i) {
        DhKey a, b;
        CHECK(a.public_key() != b.public_key());
        auto sa = a.shared_secret(b.public_key());
        auto sb = b.shared_secret(a.public_key());
        REQUIRE(sa && sb);
        CHECK(*sa == *sb);
    }
    DhKey a;
    DhPublic y{};
    CHECK(!a.shared_secret(y));  // 0
    y[95] = 1;
    CHECK(!a.shared_secret(y));  // 1
    y[95] = 2;
    CHECK(a.shared_secret(y).has_value());  // 2 is fine
    Bytes p = unhex(
        "FFFFFFFFFFFFFFFFC90FDAA22168C234C4C6628B80DC1CD129024E088A67CC74020BBEA63B139B22514A08798E3404DDEF9519B3CD3A431B"
        "302B0A6DF25F14374FE1356D6D51C245E485B576625E7EC6F44C42E9A63A36210000000000090563");
    REQUIRE(p.size() == 96);
    CHECK(!a.shared_secret(p));  // P
    Bytes pm1 = p;
    pm1[95] -= 1;
    CHECK(!a.shared_secret(pm1));  // P - 1
    Bytes pm2 = p;
    pm2[95] -= 2;
    CHECK(a.shared_secret(pm2).has_value());  // P - 2
    Bytes ff(96, 0xFF);
    CHECK(!a.shared_secret(ff));  // > P
    CHECK(!a.shared_secret(ByteSpan(ff.data(), 95)));  // wrong size
}

TEST(mse_handshake_rc4_with_padding_and_ia) {
    for (int round = 0; round < 12; ++round) {
        Hash20 ih = torrent_hash(round % 5);
        Bytes ia = bt_handshake(ih);
        Options oi, orr;
        oi.pad_cd = round % 3 == 0 ? 0 : static_cast<size_t>(random_range(0, 512));
        orr.pad_cd = round % 2 == 0 ? 0 : static_cast<size_t>(random_range(0, 512));
        oi.max_pad_ab = round < 2 ? 0 : 512;
        orr.max_pad_ab = round < 2 ? 0 : 512;
        Initiator I(ih, ia, oi);
        Responder R(lookup_for(5), orr);
        size_t chunk = round % 4 == 0 ? 1 : round % 4 == 1 ? 7 : round % 4 == 2 ? 100 : 4096;
        Outcome o = run(I, R, chunk, "hello from A", "hello from B");
        REQUIRE(o.i_status == Status::done);
        REQUIRE(o.r_status == Status::done);
        CHECK(o.i_method == Method::rc4);
        CHECK(o.r_method == Method::rc4);
        CHECK(o.r_hash == ih);
        Bytes expect_r = ia;
        Bytes tail = to_bytes("hello from A");
        expect_r.insert(expect_r.end(), tail.begin(), tail.end());
        CHECK(o.r_received == expect_r);
        CHECK(o.i_received == to_bytes("hello from B"));
    }
}

TEST(mse_handshake_plaintext_selection) {
    Hash20 ih = torrent_hash(1);
    Bytes ia = bt_handshake(ih);
    Options orr;
    orr.prefer_rc4 = false;  // libtorrent's default: plaintext when both are offered
    Initiator I(ih, ia);
    Responder R(lookup_for(3), orr);
    Outcome o = run(I, R, 33, "A-plain", "B-plain");
    REQUIRE(o.i_status == Status::done);
    REQUIRE(o.r_status == Status::done);
    CHECK(o.i_method == Method::plaintext);
    CHECK(o.r_method == Method::plaintext);
    Bytes expect_r = ia;
    Bytes tail = to_bytes("A-plain");
    expect_r.insert(expect_r.end(), tail.begin(), tail.end());
    CHECK(o.r_received == expect_r);  // IA itself was RC4-encrypted, the rest plain
    CHECK(o.i_received == to_bytes("B-plain"));

    // A forced initiator only offers RC4, so RC4 is selected regardless.
    Options of;
    of.policy = Policy::forced;
    Initiator I2(ih, ia, of);
    Responder R2(lookup_for(3), orr);
    Outcome o2 = run(I2, R2, 50, "x", "y");
    REQUIRE(o2.i_status == Status::done);
    CHECK(o2.i_method == Method::rc4);
    CHECK(o2.r_method == Method::rc4);
}

TEST(mse_handshake_empty_ia_and_many_torrents) {
    Hash20 ih = torrent_hash(41);
    Initiator I(ih, {});
    Responder R(lookup_for(50));
    Outcome o = run(I, R, 64, "after", "reply");
    REQUIRE(o.r_status == Status::done);
    CHECK(o.r_hash == ih);
    CHECK(o.r_received == to_bytes("after"));
    CHECK(o.i_received == to_bytes("reply"));
}

TEST(mse_handshake_rejections) {
    Hash20 ih = torrent_hash(99);
    {  // torrent unknown to the responder
        Initiator I(ih, bt_handshake(ih));
        Responder R(lookup_for(5));
        Outcome o = run(I, R, 200, "", "");
        CHECK(o.r_status == Status::failed);
        CHECK(R.error() == Errc::protocol_error);
        CHECK(o.i_status == Status::in_progress);  // engine's timeout/close ends it
    }
    {  // disabled policy
        Options od;
        od.policy = Policy::disabled;
        Initiator I(ih, {}, od);
        Bytes out;
        I.start(out);
        CHECK(out.empty());
        CHECK(I.status() == Status::failed);
        Responder R(lookup_for(1), od);
        Bytes junk(100, 1);
        CHECK(R.on_data(junk, out) == Status::failed);
    }
    {  // IA too large
        Bytes big(70000, 0);
        Initiator I(ih, big);
        Bytes out;
        I.start(out);
        CHECK(I.status() == Status::failed);
    }
    {  // degenerate DH key from the peer
        Responder R(lookup_for(1));
        Bytes zeros(96, 0), out;
        CHECK(R.on_data(zeros, out) == Status::failed);
        Initiator I(ih, {});
        I.start(out);
        Bytes ones(96, 0);
        ones[95] = 1;
        CHECK(I.on_data(ones, out) == Status::failed);
    }
}

TEST(mse_garbage_resync_limits) {
    // Responder: after a valid-looking Ya, HASH('req1', S) must appear within 628
    // bytes of the connection start.
    for (int round = 0; round < 3; ++round) {
        Responder R(lookup_for(1));
        DhKey fake;
        Bytes stream(fake.public_key().begin(), fake.public_key().end());
        Bytes garbage(700);
        random_bytes(garbage);
        stream.insert(stream.end(), garbage.begin(), garbage.end());
        Bytes out;
        size_t failed_at = 0;
        for (size_t i = 0; i < stream.size(); ++i) {
            if (R.on_data(ByteSpan(&stream[i], 1), out) == Status::failed) {
                failed_at = i + 1;
                break;
            }
        }
        CHECK_EQ(failed_at, size_t{628});
        CHECK_EQ(out.size() >= 96, true);  // it did answer with Yb after 96 bytes
    }
    // Initiator: ENCRYPT(VC) must appear within 616 bytes of the responder's stream.
    for (int round = 0; round < 3; ++round) {
        Initiator I(torrent_hash(0), {});
        Bytes out;
        I.start(out);
        DhKey fake;
        Bytes stream(fake.public_key().begin(), fake.public_key().end());
        Bytes garbage(700);
        random_bytes(garbage);
        stream.insert(stream.end(), garbage.begin(), garbage.end());
        size_t failed_at = 0;
        for (size_t pos = 0; pos < stream.size();) {
            size_t n = std::min<size_t>(stream.size() - pos, random_range(1, 50));
            if (I.on_data(ByteSpan(stream.data() + pos, n), out) == Status::failed) {
                failed_at = pos + n;
                break;
            }
            pos += n;
        }
        CHECK(failed_at >= 616);
        CHECK(failed_at < 616 + 50);
        CHECK(I.status() == Status::failed);
    }
    // Completely random bytes are never mistaken for a handshake.
    for (int round = 0; round < 3; ++round) {
        Responder R(lookup_for(3));
        Bytes junk(2000);
        random_bytes(junk);
        Bytes out;
        CHECK(R.on_data(junk, out) == Status::failed);
    }
}

TEST(mse_corrupted_stream_rejected) {
    // Flip a byte inside the encrypted part of step 3: the responder then sees a
    // non-zero VC (or unknown torrent) and fails instead of producing garbage.
    Hash20 ih = torrent_hash(2);
    Options o;
    o.max_pad_ab = 0;
    Initiator I(ih, bt_handshake(ih), o);
    Responder R(lookup_for(3), o);
    Bytes to_r, to_i;
    I.start(to_r);
    CHECK(R.on_data(to_r, to_i) == Status::in_progress);
    to_r.clear();
    CHECK(I.on_data(to_i, to_r) == Status::in_progress);
    REQUIRE(to_r.size() > 40 + 3);
    to_r[40 + 2] ^= 0x01;  // inside ENCRYPT(VC)
    Bytes out;
    CHECK(R.on_data(to_r, out) == Status::failed);
}

TEST(mse_classify_incoming) {
    Bytes hs = bt_handshake(torrent_hash(0));
    CHECK(classify_incoming({}) == Incoming::need_more);
    CHECK(classify_incoming(ByteSpan(hs.data(), 1)) == Incoming::need_more);
    CHECK(classify_incoming(ByteSpan(hs.data(), 19)) == Incoming::need_more);
    CHECK(classify_incoming(ByteSpan(hs.data(), 20)) == Incoming::plaintext);
    CHECK(classify_incoming(hs) == Incoming::plaintext);
    Bytes enc = hs;
    enc[5] ^= 0x20;
    CHECK(classify_incoming(enc) == Incoming::encrypted);
    u8 first = 0x77;
    CHECK(classify_incoming(ByteSpan(&first, 1)) == Incoming::encrypted);
    CHECK(std::string(policy_name(Policy::forced)) == "forced");
}
