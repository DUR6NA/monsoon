#include "engine/peer.hpp"

#include <algorithm>

#include "base/log.hpp"
#include "engine/session.hpp"
#include "engine/torrent.hpp"
#include "wire/messages.hpp"

namespace mn::engine {

namespace {
constexpr size_t kMaxUploadQueue = 500;
constexpr size_t kSendWatermark = 1u << 20;   // stop serving when this much is queued
constexpr int kMaxDiskReads = 4;
constexpr auto kRequestTimeout = std::chrono::seconds(45);
constexpr auto kInactivityTimeout = std::chrono::minutes(3);
constexpr auto kKeepAlive = std::chrono::seconds(110);
}  // namespace

Peer::Peer(Session& s, Torrent* t, std::unique_ptr<Transport> tr, Endpoint ep, Options opts)
    : session_(s), torrent_(t), transport_(std::move(tr)), ep_(ep), opts_(opts), key_(s.next_peer_key()),
      parser_(true) {
    alive_ = std::make_shared<bool>(true);
}

Peer::~Peer() {
    *alive_ = false;
    if (transport_) transport_->close();
    session_.limiter_down().cancel(key_ * 2);
    session_.limiter_up().cancel(key_ * 2 + 1);
}

bool Peer::torrent_ready() const { return torrent_ && torrent_->has_metadata(); }

float Peer::progress() const {
    if (seed_ || have_all_) return 1.f;
    if (has_.empty()) return 0.f;
    return static_cast<float>(has_.count()) / static_cast<float>(has_.size());
}

i64 Peer::seconds_connected(TimePoint now) const {
    return connected_at_ == TimePoint{} ? 0 : std::chrono::duration_cast<Seconds>(now - connected_at_).count();
}
i64 Peer::seconds_since_unchoked(TimePoint now) const {
    return unchoked_at_ == TimePoint{} ? 0 : std::chrono::duration_cast<Seconds>(now - unchoked_at_).count();
}

// ---------------------------------------------------------------------------
// Startup and transport
// ---------------------------------------------------------------------------
void Peer::start() {
    connected_at_ = last_recv_ = last_send_ = session_.now();
    auto alive = alive_;
    transport_->on_data = [this, alive](ByteSpan d) {
        if (*alive) on_transport_data(d);
    };
    transport_->on_close = [this, alive](Error e) {
        if (!*alive) return;
        FailReason r = e == Errc::connection_reset ? FailReason::reset : e == Errc::eof ? FailReason::other : FailReason::other;
        if (state_ == State::encrypting) r = FailReason::encryption;
        else if (state_ == State::handshake) r = FailReason::handshake;
        disconnect(e == Errc::eof ? "peer closed the connection" : e.message(), r);
    };
    transport_->on_drained = [this, alive] {
        if (*alive) serve_uploads();
    };
    transport_->start();

    if (opts_.outgoing) {
        if (!torrent_) {
            disconnect("no torrent");
            return;
        }
        info_hash_ = torrent_->handshake_hash();
        if (opts_.encrypt) {
            state_ = State::encrypting;
            // Our BitTorrent handshake rides along as the initial payload.
            Bytes hs;
            wire::Handshake h;
            h.info_hash = info_hash_;
            h.peer_id = session_.peer_id();
            h.set_extensions(true);
            h.set_fast(true);
            h.set_dht(session_.dht_enabled() && !torrent_->is_private());
            h.set_v2(torrent_->info_hashes().has_v2());
            wire::encode_handshake(hs, h);
            wire::mse::Options o;
            o.policy = session_.encryption_policy() == EncryptionPolicy::require ? wire::mse::Policy::forced : wire::mse::Policy::prefer;
            mse_out_ = std::make_unique<wire::mse::Initiator>(info_hash_, ByteSpan(hs), o);
            Bytes out;
            mse_out_->start(out);
            send_raw(std::move(out));
            sent_handshake_ = true;
        } else {
            send_handshake();
        }
    } else {
        // Incoming: wait for the first bytes to tell plaintext from MSE.
        detecting_ = true;
    }
}

void Peer::send_raw(Bytes data) {
    if (closed_ || data.empty()) return;
    last_send_ = session_.now();
    transport_->write(std::move(data));
}

void Peer::send(Bytes data) {
    if (closed_ || data.empty()) return;
    if (enc_) enc_->process(MutByteSpan(data.data(), data.size()));
    send_raw(std::move(data));
}

// This peer's share of the tightest download limit on its path (bytes/s), 0 if unlimited.
i64 Peer::download_share() const {
    double best = 0;
    auto consider = [&](i64 limit, int peers) {
        if (limit <= 0) return;
        double s = static_cast<double>(limit) / std::max(1, peers);
        if (best == 0 || s < best) best = s;
    };
    consider(session_.effective_down_limit(), session_.downloading_peers());
    if (torrent_) consider(torrent_->own_down_limit(), torrent_->downloading_peers());
    return static_cast<i64>(best);
}

void Peer::charge_download(size_t n) {
    std::vector<RateLimiter::Id> path = torrent_ ? torrent_->download_path() : std::vector<RateLimiter::Id>{session_.global_down()};
    auto& lim = session_.limiter_down();
    lim.charge(path, static_cast<i64>(n));
    if (!lim.available(path) && !waiting_download_quota_) {
        waiting_download_quota_ = true;
        transport_->set_read_paused(true);
        auto alive = alive_;
        lim.wait(key_ * 2, path, 1, [this, alive](i64) {
            if (!*alive) return;
            waiting_download_quota_ = false;
            if (closed_) return;
            transport_->set_read_paused(false);
            fill_requests();  // requests are held back while over the limit
        });
    }
}

void Peer::on_transport_data(ByteSpan data) {
    if (closed_) return;
    last_recv_ = session_.now();
    session_.count_down(data.size());
    charge_download(data.size());

    if (detecting_) {
        detect_buf_.insert(detect_buf_.end(), data.begin(), data.end());
        auto kind = wire::mse::classify_incoming(ByteSpan(detect_buf_));
        if (kind == wire::mse::Incoming::need_more) return;
        detecting_ = false;
        Bytes buf = std::move(detect_buf_);
        if (kind == wire::mse::Incoming::plaintext) {
            if (session_.encryption_policy() == EncryptionPolicy::require) {
                session_.note_encryption_mismatch();
                disconnect("plaintext connection rejected (encryption required)", FailReason::encryption);
                return;
            }
            on_plain(ByteSpan(buf));
            return;
        }
        if (session_.encryption_policy() == EncryptionPolicy::disabled) {
            disconnect("encrypted connection rejected (encryption disabled)", FailReason::encryption);
            return;
        }
        state_ = State::encrypting;
        wire::mse::Options o;
        o.policy = session_.encryption_policy() == EncryptionPolicy::require ? wire::mse::Policy::forced : wire::mse::Policy::prefer;
        mse_in_ = std::make_unique<wire::mse::Responder>([this](const Hash20& req2) { return session_.find_hash_by_req2(req2); }, o);
        detect_buf_ = std::move(buf);  // keeps the bytes alive while the responder parses them
        data = ByteSpan(detect_buf_);
    }

    if (mse_out_ || mse_in_) {
        Bytes out;
        wire::mse::Handshaker* hs = mse_out_ ? static_cast<wire::mse::Handshaker*>(mse_out_.get()) : mse_in_.get();
        auto st = mse_out_ ? mse_out_->on_data(data, out) : mse_in_->on_data(data, out);
        if (!out.empty()) send_raw(std::move(out));
        if (st == wire::mse::Status::failed) {
            if (mse_in_) session_.note_encryption_mismatch();
            disconnect("encryption handshake failed: " + hs->error().message(), FailReason::encryption);
            return;
        }
        if (st == wire::mse::Status::in_progress) return;
        // Done.
        if (hs->method() == wire::mse::Method::rc4) {
            enc_.emplace(hs->encryptor());
            dec_.emplace(hs->decryptor());
            encrypted_ = true;
        }
        Bytes rest = std::move(hs->payload());
        if (mse_in_) info_hash_ = mse_in_->info_hash();
        mse_out_.reset();
        mse_in_.reset();
        detect_buf_.clear();
        state_ = State::handshake;
        if (!rest.empty()) on_plain(ByteSpan(rest));
        return;
    }

    if (dec_) {
        Bytes plain(data.begin(), data.end());
        dec_->process(MutByteSpan(plain.data(), plain.size()));
        on_plain(ByteSpan(plain));
    } else {
        on_plain(data);
    }
}

void Peer::on_plain(ByteSpan data) {
    if (closed_) return;
    parser_.feed(data);
    process_messages();
}

void Peer::process_messages() {
    wire::Message m;
    while (!closed_) {
        auto st = parser_.next(m);
        if (st == wire::ParseStatus::need_more) return;
        if (st == wire::ParseStatus::error) {
            disconnect("protocol error: " + parser_.error().message(), FailReason::protocol);
            return;
        }
        handle(m);
    }
}

// ---------------------------------------------------------------------------
// Handshake
// ---------------------------------------------------------------------------
void Peer::send_handshake() {
    wire::Handshake h;
    h.info_hash = info_hash_;
    h.peer_id = session_.peer_id();
    h.set_extensions(true);
    h.set_fast(true);
    h.set_dht(session_.dht_enabled() && torrent_ && !torrent_->is_private());
    h.set_v2(torrent_ && torrent_->info_hashes().has_v2());
    Bytes out;
    wire::encode_handshake(out, h);
    send(std::move(out));
    sent_handshake_ = true;
}

void Peer::on_handshake_info_hash(const Hash20& ih) {
    if (!torrent_) {
        Torrent* t = session_.attach_incoming(this, ih);
        if (!t) {
            disconnect("unknown torrent", FailReason::handshake);
            return;
        }
        torrent_ = t;
    } else if (!torrent_->matches_handshake(ih)) {
        disconnect("info-hash mismatch", FailReason::handshake);
        return;
    }
    info_hash_ = ih;
    // BEP 52 upgrade: an incoming peer greeting a hybrid torrent with the v1
    // hash and the v2 bit set gets the v2 hash back, making this a v2
    // connection (hash requests allowed; libtorrent requires it).
    const InfoHashes& hs = torrent_->info_hashes();
    if (!opts_.outgoing && !sent_handshake_ && hs.v1 && hs.v2 && ih == *hs.v1 && parser_.handshake().supports_v2())
        info_hash_ = hs.v2_truncated();
    if (torrent_->has_metadata()) parser_.set_num_pieces(torrent_->num_pieces());
    if (!sent_handshake_) send_handshake();
}

bool Peer::v2_connection() const {
    return torrent_ && torrent_->info_hashes().has_v2() && info_hash_ == torrent_->info_hashes().v2_truncated();
}

size_t Peer::send_queue_bytes() const { return transport_ ? transport_->queued_bytes() : 0; }

void Peer::on_handshake_complete() {
    const auto& hs = parser_.handshake();
    if (hs.peer_id == session_.peer_id()) {
        disconnect("connected to ourselves", FailReason::handshake);
        return;
    }
    fast_ = hs.supports_fast();
    ext_ = hs.supports_extensions();
    dht_ = hs.supports_dht();
    v2_ = hs.supports_v2();
    client_ = wire::client_name(hs.peer_id);
    state_ = State::active;
    connected_at_ = session_.now();
    if (!torrent_) {
        disconnect("no torrent");
        return;
    }
    if (!torrent_->on_peer_connected(*this)) return;  // may disconnect (limits, duplicates)
    if (ext_) send_extended_handshake();
    send_bitfield();
    if (dht_ && session_.dht_enabled() && !torrent_->is_private()) {
        Bytes out;
        wire::encode_port(out, session_.listen_port());
        send(std::move(out));
    }
}

void Peer::send_extended_handshake() {
    wire::ExtendedHandshake h;
    h.set_id(wire::ext::ut_metadata_name, wire::ext::ut_metadata);
    if (!torrent_->is_private() && session_.cfg().enable_pex) h.set_id(wire::ext::ut_pex_name, wire::ext::ut_pex);
    h.set_id(wire::ext::upload_only_name, wire::ext::upload_only);
    h.set_id("lt_donthave", wire::ext::lt_donthave);
    h.listen_port = session_.listen_port();
    h.client = session_.cfg().anonymous_mode ? std::string() : std::string("Monsoon 0.1.0");
    h.your_ip = ep_.addr.unmapped();
    h.reqq = 500;
    if (torrent_->has_metadata()) h.metadata_size = torrent_->metadata_size();
    h.upload_only = torrent_->is_seeding();
    h.prefers_encryption = session_.encryption_policy() != EncryptionPolicy::disabled;
    Bytes out;
    wire::encode_extended_handshake(out, h);
    send(std::move(out));
}

void Peer::send_bitfield() {
    Bytes out;
    if (!torrent_ready()) {
        if (fast_) wire::encode_have_none(out);
    } else {
        const Bitfield& have = torrent_->have();
        if (fast_ && have.all()) wire::encode_have_all(out);
        else if (fast_ && have.none()) wire::encode_have_none(out);
        else if (!have.none()) wire::encode_bitfield(out, have);
    }
    if (!out.empty()) send(std::move(out));
}

void Peer::on_metadata_ready() {
    if (closed_) return;
    parser_.set_num_pieces(torrent_->num_pieces());
    // Re-interpret what the peer told us before we knew the piece count.
    if (!has_.empty() && has_.size() != torrent_->num_pieces()) {
        Bitfield b(torrent_->num_pieces());
        for (size_t i = 0; i < std::min(has_.size(), b.size()); ++i)
            if (has_.get(i)) b.set(i);
        has_ = std::move(b);
    } else if (has_.empty()) {
        has_ = Bitfield(torrent_->num_pieces(), have_all_);
    }
    for (u32 p : pending_haves_)
        if (p < has_.size()) has_.set(p);
    pending_haves_.clear();
    if (have_all_) has_.set_all();
    seed_ = has_.all();
    if (!counted_availability_) {
        if (seed_) torrent_->picker().add_seed();
        else torrent_->picker().inc_availability(has_);
        counted_availability_ = true;
    }
    send_bitfield();
    update_interest();
}

// ---------------------------------------------------------------------------
// Messages
// ---------------------------------------------------------------------------
void Peer::handle(const wire::Message& m) {
    using T = wire::MessageType;
    switch (m.type) {
        case T::handshake_info_hash: on_handshake_info_hash(parser_.handshake().info_hash); return;
        case T::handshake: on_handshake_complete(); return;
        case T::keep_alive: return;
        default: break;
    }
    if (state_ != State::active || !torrent_) return;
    auto& picker = torrent_->picker();
    bool ready = torrent_ready();
    switch (m.type) {
        case T::choke:
            peer_choking_ = true;
            // Without the fast extension a choke cancels everything we asked for.
            if (!fast_) abort_all_requests();
            break;
        case T::unchoke:
            peer_choking_ = false;
            fill_requests();
            break;
        case T::interested:
            peer_interested_ = true;
            break;
        case T::not_interested:
            peer_interested_ = false;
            break;
        case T::have:
            if (!ready) {
                pending_haves_.push_back(m.index);
                break;
            }
            if (m.index >= has_.size() || has_.get(m.index)) break;
            has_.set(m.index);
            if (counted_availability_) picker.inc_availability(m.index);
            if (has_.all() && !seed_) {
                seed_ = true;
            }
            update_interest();
            fill_requests();
            break;
        case T::bitfield: {
            if (got_bitfield_) {
                disconnect("duplicate bitfield", FailReason::protocol);
                return;
            }
            got_bitfield_ = true;
            if (!ready) {
                has_ = Bitfield::from_bytes(m.payload, m.payload.size() * 8);
                break;
            }
            has_ = Bitfield::from_bytes(m.payload, torrent_->num_pieces());
            seed_ = has_.all();
            if (seed_) picker.add_seed();
            else picker.inc_availability(has_);
            counted_availability_ = true;
            update_interest();
            break;
        }
        case T::have_all:
            got_bitfield_ = true;
            have_all_ = true;
            seed_ = true;
            if (ready) {
                has_ = Bitfield(torrent_->num_pieces(), true);
                picker.add_seed();
                counted_availability_ = true;
                update_interest();
            }
            break;
        case T::have_none:
            got_bitfield_ = true;
            if (ready) {
                has_ = Bitfield(torrent_->num_pieces());
                counted_availability_ = true;
            }
            break;
        case T::request: on_request(m); break;
        case T::piece: on_piece(m); break;
        case T::cancel:
            uploads_.erase(std::remove_if(uploads_.begin(), uploads_.end(),
                                          [&](const In& r) { return r.piece == m.index && r.begin == m.begin && r.length == m.length; }),
                           uploads_.end());
            break;
        case T::port:
            if (dht_ && m.port) session_.add_dht_node(Endpoint(ep_.addr, m.port));
            break;
        case T::suggest_piece:
            if (ready && m.index < torrent_->num_pieces() && suggested_.size() < 32) suggested_.push_back(m.index);
            break;
        case T::reject_request: {
            if (!ready) break;
            wire::BlockRef b{m.index, m.begin / wire::block_size};
            auto it = std::find_if(requests_.begin(), requests_.end(), [&](const Out& o) { return o.b == b; });
            if (it != requests_.end()) {
                picker.abort_request(b, key_);
                requests_.erase(it);
            }
            fill_requests();
            break;
        }
        case T::allowed_fast:
            if (ready && m.index < torrent_->num_pieces() && allowed_fast_in_.size() < 64) allowed_fast_in_.push_back(m.index);
            if (peer_choking_) fill_requests();
            break;
        case T::extended: on_extended(m); break;
        case T::hash_request:
        case T::hashes:
        case T::hash_reject:
            torrent_->on_hash_message(*this, m);
            break;
        default:
            break;
    }
}

void Peer::on_extended(const wire::Message& m) {
    if (m.ext_id == 0) {
        wire::ExtendedHandshake h;
        if (wire::parse_extended_handshake(m.payload, h)) {
            disconnect("bad extended handshake", FailReason::protocol);
            return;
        }
        ext_metadata_ = h.id_of(wire::ext::ut_metadata_name);
        ext_pex_ = h.id_of(wire::ext::ut_pex_name);
        ext_upload_only_ = h.id_of(wire::ext::upload_only_name);
        ext_donthave_ = h.id_of("lt_donthave");
        ext_holepunch_ = h.id_of(wire::ext::ut_holepunch_name);
        if (h.metadata_size) metadata_size_ = *h.metadata_size;
        if (h.reqq) their_reqq_ = std::clamp<u32>(*h.reqq, 4, 2000);
        if (!h.client.empty()) client_ = h.client;
        upload_only_ = h.upload_only;
        torrent_->on_extended_handshake(*this, h);
        return;
    }
    switch (m.ext_id) {
        case wire::ext::ut_metadata: {
            wire::MetadataMessage mm;
            if (wire::parse_metadata_message(m.payload, mm)) return;
            if (mm.type == wire::MetadataMsgType::request) {
                Bytes out;
                const std::string& info = torrent_->metadata_bytes();
                if (info.empty() || torrent_->is_private() || !ext_metadata_) {
                    if (ext_metadata_) wire::encode_metadata_reject(out, ext_metadata_, mm.piece);
                } else {
                    size_t off = static_cast<size_t>(mm.piece) * 16384;
                    if (off >= info.size()) wire::encode_metadata_reject(out, ext_metadata_, mm.piece);
                    else {
                        size_t len = std::min<size_t>(16384, info.size() - off);
                        wire::encode_metadata_data(out, ext_metadata_, mm.piece, info.size(), as_bytes(info).subspan(off, len));
                    }
                }
                if (!out.empty()) send(std::move(out));
            } else if (mm.type == wire::MetadataMsgType::data) {
                torrent_->on_metadata_piece(*this, mm.piece, mm.total_size, mm.data);
            } else {
                torrent_->on_metadata_reject(*this, mm.piece);
            }
            break;
        }
        case wire::ext::ut_pex: {
            if (torrent_->is_private()) break;
            wire::PexMessage pm;
            if (!wire::parse_pex(m.payload, pm)) torrent_->on_pex(*this, pm);
            break;
        }
        case wire::ext::upload_only: {
            bool uo = false;
            if (!wire::parse_upload_only(m.payload, uo)) upload_only_ = uo;
            break;
        }
        case wire::ext::lt_donthave: {
            u32 piece = 0;
            if (!wire::parse_donthave(m.payload, piece) && torrent_ready() && piece < has_.size() && has_.get(piece)) {
                has_.clear(piece);
                if (counted_availability_) {
                    if (seed_) {
                        torrent_->picker().remove_seed();
                        torrent_->picker().inc_availability(has_);
                        seed_ = false;
                    } else {
                        torrent_->picker().dec_availability(piece);
                    }
                }
                update_interest();
            }
            break;
        }
        default:
            break;
    }
}

void Peer::request_metadata_piece(u32 piece) {
    if (!ext_metadata_ || closed_) return;
    Bytes out;
    wire::encode_metadata_request(out, ext_metadata_, piece);
    send(std::move(out));
}

void Peer::send_hash_request(const wire::HashRequest& req) {
    if (closed_ || state_ != State::active) return;
    Bytes out;
    wire::encode_hash_request(out, req);
    send(std::move(out));
}

void Peer::send_hashes(const wire::HashRequest& req, std::span<const Hash32> hashes) {
    if (closed_ || state_ != State::active) return;
    Bytes out;
    out.reserve(53 + hashes.size() * 32);
    Bytes list;
    list.reserve(hashes.size() * 32);
    for (const auto& h : hashes) list.insert(list.end(), h.bytes.begin(), h.bytes.end());
    wire::encode_hashes(out, req, ByteSpan(list));
    send(std::move(out));
}

void Peer::send_hash_reject(const wire::HashRequest& req) {
    if (closed_ || state_ != State::active) return;
    Bytes out;
    wire::encode_hash_reject(out, req);
    send(std::move(out));
}

void Peer::send_pex(const wire::PexMessage& msg) {
    if (!ext_pex_ || closed_ || (msg.added.empty() && msg.dropped.empty())) return;
    Bytes out;
    wire::encode_pex(out, ext_pex_, msg);
    send(std::move(out));
}

// ---------------------------------------------------------------------------
// Downloading
// ---------------------------------------------------------------------------
void Peer::update_interest() {
    if (closed_ || state_ != State::active || !torrent_ready()) return;
    bool want = !torrent_->is_paused_or_seeding() && torrent_->picker().is_interesting(seed_ ? nullptr : &has_);
    if (want == am_interested_) return;
    am_interested_ = want;
    Bytes out;
    if (want) wire::encode_interested(out);
    else wire::encode_not_interested(out);
    send(std::move(out));
    if (want) fill_requests();
}

void Peer::fill_requests() {
    if (closed_ || state_ != State::active || !torrent_ready() || !am_interested_) return;
    if (torrent_->is_paused_or_seeding() || session_.disk_throttled()) return;
    bool choked = peer_choking_;
    if (choked && allowed_fast_in_.empty()) return;
    // Keep ~2 s of data in flight (bandwidth-delay product), within the peer's limit.
    double rate = std::max(down_.smooth(), 16.0 * 1024);
    size_t target = static_cast<size_t>(rate * 2.0 / wire::block_size) + 4;
    target = std::clamp<size_t>(target, snubbed_ ? 1 : 4, std::min<size_t>(their_reqq_, 400));
    // Download limits: peers send what we request, so the limit is enforced by
    // requesting, not just by pausing reads (data in flight would arrive anyway,
    // buffered by the OS). Each peer may have about a second of its share of
    // the limit outstanding, and nothing new is asked for while over budget.
    if (i64 share = download_share(); share > 0) {
        if (!session_.limiter_down().available(torrent_->download_path())) return;
        size_t cap = static_cast<size_t>(std::max<i64>(1, share / static_cast<i64>(wire::block_size)));
        target = std::min(target, cap);
    }
    if (requests_.size() >= target) return;
    wire::PickOptions o;
    o.speed = rate > 1024.0 * 1024 ? wire::SpeedClass::fast : rate > 64.0 * 1024 ? wire::SpeedClass::medium : wire::SpeedClass::slow;
    o.prefer_whole_pieces = o.speed == wire::SpeedClass::fast;
    o.sequential = torrent_->sequential();
    o.deadlines = torrent_->deadlines();
    o.suggested = suggested_;
    o.choked = choked;
    o.allowed_fast = allowed_fast_in_;
    std::vector<wire::BlockRef> picked;
    torrent_->picker().pick(key_, seed_ ? nullptr : &has_, static_cast<u32>(target - requests_.size()), o, picked);
    if (picked.empty()) return;
    Bytes out;
    TimePoint now = session_.now();
    auto& picker = torrent_->picker();
    for (const auto& b : picked) {
        u32 len = picker.block_length(b);
        wire::encode_request(out, b.piece, b.block * wire::block_size, len);
        requests_.push_back({b, now});
    }
    send(std::move(out));
}

void Peer::abort_all_requests() {
    if (!torrent_ready()) {
        requests_.clear();
        return;
    }
    for (const auto& o : requests_) torrent_->picker().abort_request(o.b, key_);
    requests_.clear();
}

void Peer::cancel_block(wire::BlockRef b) {
    auto it = std::find_if(requests_.begin(), requests_.end(), [&](const Out& o) { return o.b == b; });
    if (it == requests_.end()) return;
    requests_.erase(it);
    Bytes out;
    wire::encode_cancel(out, b.piece, b.block * wire::block_size, torrent_->picker().block_length(b));
    send(std::move(out));
}

void Peer::on_piece(const wire::Message& m) {
    if (!torrent_ready()) return;
    wire::BlockRef b{m.index, m.begin / wire::block_size};
    if (m.begin % wire::block_size != 0) return;
    auto it = std::find_if(requests_.begin(), requests_.end(), [&](const Out& o) { return o.b == b; });
    bool requested = it != requests_.end();
    if (requested) requests_.erase(it);
    last_piece_ = session_.now();
    snubbed_ = false;
    down_.add(m.payload.size());
    session_.count_payload_down(m.payload.size());
    torrent_->on_block(*this, b, m.payload, requested);
    fill_requests();
}

// ---------------------------------------------------------------------------
// Uploading
// ---------------------------------------------------------------------------
void Peer::set_choked(bool choke) {
    if (closed_ || state_ != State::active || choke == am_choking_) return;
    am_choking_ = choke;
    Bytes out;
    if (choke) {
        wire::encode_choke(out);
        if (fast_)
            for (const auto& r : uploads_) wire::encode_reject_request(out, r.piece, r.begin, r.length);
        uploads_.clear();
    } else {
        wire::encode_unchoke(out);
        unchoked_at_ = session_.now();
    }
    send(std::move(out));
}

void Peer::on_request(const wire::Message& m) {
    if (!torrent_ready()) return;
    bool valid = m.index < torrent_->num_pieces() && torrent_->have().get(m.index) && m.length > 0 &&
                 m.length <= 128 * 1024 && static_cast<u64>(m.begin) + m.length <= torrent_->piece_size(m.index);
    if (!valid || am_choking_ || uploads_.size() >= kMaxUploadQueue || torrent_->upload_disabled()) {
        if (fast_) {
            Bytes out;
            wire::encode_reject_request(out, m.index, m.begin, m.length);
            send(std::move(out));
        }
        if (!valid && !torrent_->have().get(m.index) && m.index < torrent_->num_pieces()) return;
        return;
    }
    uploads_.push_back({m.index, m.begin, m.length});
    serve_uploads();
}

void Peer::serve_uploads() {
    if (closed_ || am_choking_) return;
    while (!uploads_.empty() && disk_reads_in_flight_ < kMaxDiskReads && transport_->queued_bytes() < kSendWatermark &&
           !waiting_upload_quota_) {
        In r = uploads_.front();
        // Upload rate limit: reserve the bytes before reading from disk. A
        // partial grant waits for the remainder (FIFO across peers).
        if (!upload_prepaid_) {
            std::vector<RateLimiter::Id> path = torrent_->upload_path();
            auto& lim = session_.limiter_up();
            i64 g = lim.take(path, r.length);
            if (g < static_cast<i64>(r.length)) {
                waiting_upload_quota_ = true;
                auto alive = alive_;
                lim.wait(key_ * 2 + 1, path, static_cast<i64>(r.length) - g, [this, alive](i64) {
                    if (!*alive) return;
                    waiting_upload_quota_ = false;
                    upload_prepaid_ = true;
                    serve_uploads();
                });
                return;
            }
        }
        upload_prepaid_ = false;
        uploads_.pop_front();
        ++disk_reads_in_flight_;
        auto alive = alive_;
        torrent_->read_block(r.piece, r.begin, r.length, [this, alive, r](Error e, Bytes data) {
            if (!*alive) return;
            --disk_reads_in_flight_;
            if (closed_) return;
            if (e || data.size() != r.length) {
                disconnect("disk read failed: " + e.message());
                return;
            }
            Bytes out;
            wire::encode_piece(out, r.piece, r.begin, ByteSpan(data));
            up_.add(r.length);
            session_.count_payload_up(r.length);
            torrent_->count_upload(r.length);
            send(std::move(out));
            serve_uploads();
        });
    }
}

void Peer::send_have(u32 piece) {
    if (closed_ || state_ != State::active) return;
    Bytes out;
    wire::encode_have(out, piece);
    send(std::move(out));
}

// ---------------------------------------------------------------------------
// Housekeeping
// ---------------------------------------------------------------------------
void Peer::tick(TimePoint now) {
    if (closed_) return;
    // Rates tick once per second.
    i64 sec = std::chrono::duration_cast<Seconds>(now.time_since_epoch()).count();
    if (sec != last_rate_tick_) {
        last_rate_tick_ = sec;
        down_.tick();
        up_.tick();
    }
    if (state_ != State::active) {
        if (now - connected_at_ > std::chrono::seconds(20)) {
            disconnect(state_ == State::encrypting ? "encryption handshake timed out" : "handshake timed out",
                       state_ == State::encrypting ? FailReason::encryption : FailReason::timeout);
        }
        return;
    }
    if (now - last_recv_ > kInactivityTimeout) {
        disconnect("no activity for 3 minutes", FailReason::timeout);
        return;
    }
    if (now - last_send_ > kKeepAlive) {
        Bytes out;
        wire::encode_keep_alive(out);
        send(std::move(out));
    }
    // Requests that never arrived: give them to someone else.
    if (!requests_.empty() && torrent_ready()) {
        TimePoint ref = std::max(last_piece_, requests_.front().sent);
        if (now - ref > kRequestTimeout) {
            snubbed_ = true;
            abort_all_requests();
        }
    }
    if (!uploads_.empty()) serve_uploads();
    if (am_interested_ && requests_.size() < 4) fill_requests();
}

void Peer::disconnect(std::string why, FailReason reason) {
    if (closed_) return;
    closed_ = true;
    close_reason_ = why;
    MN_DEBUG("peer", "{} disconnected: {}", ep_.to_string(), why);
    if (torrent_ && torrent_ready()) {
        abort_all_requests();
        torrent_->picker().abort_peer(key_);
        if (counted_availability_) {
            if (seed_) torrent_->picker().remove_seed();
            else torrent_->picker().dec_availability(has_);
            counted_availability_ = false;
        }
    }
    if (transport_) transport_->close();
    session_.limiter_down().cancel(key_ * 2);
    session_.limiter_up().cancel(key_ * 2 + 1);
    if (torrent_) torrent_->on_peer_disconnected(*this, reason, state_ == State::active);
    else session_.on_pending_closed(this);
}

std::vector<wire::PeerId> Peer::hashfail_ids() const { return {key_}; }

}  // namespace mn::engine
