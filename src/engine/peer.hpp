// One connection to one peer: protocol encryption (MSE/PE), the BitTorrent
// handshake, the extension protocol (metadata, PEX, upload-only, holepunch),
// the request pipeline and serving uploads from disk.
#pragma once

#include <deque>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "base/bitfield.hpp"
#include "base/endpoint.hpp"
#include "base/hash.hpp"
#include "engine/peer_list.hpp"
#include "engine/stats.hpp"
#include "engine/transport.hpp"
#include "wire/extensions.hpp"
#include "wire/mse.hpp"
#include "wire/parser.hpp"
#include "wire/picker.hpp"

namespace mn::engine {

class Session;
class Torrent;

class Peer {
public:
    struct Options {
        bool outgoing = true;
        bool encrypt = true;      // outgoing: start with an MSE handshake
        PeerSource source = PeerSource::tracker;
    };

    Peer(Session& session, Torrent* torrent, std::unique_ptr<Transport> transport, Endpoint ep, Options opts);
    ~Peer();
    Peer(const Peer&) = delete;
    Peer& operator=(const Peer&) = delete;

    void start();
    void tick(TimePoint now);
    // Closes the connection. `why` is recorded for diagnostics and the peer list.
    void disconnect(std::string why, FailReason reason = FailReason::other);
    bool closed() const { return closed_; }

    // Called by the torrent.
    void attach(Torrent* t) { torrent_ = t; }
    void on_metadata_ready();   // torrent got metadata: send bitfield, init availability
    void send_have(u32 piece);
    void set_choked(bool choke);
    void update_interest();
    void fill_requests();
    i64 download_share() const;
    void cancel_block(wire::BlockRef b);
    void send_pex(const wire::PexMessage& msg);
    void request_metadata_piece(u32 piece);
    // BEP 52 hash transfer.
    void send_hash_request(const wire::HashRequest& req);
    void send_hashes(const wire::HashRequest& req, std::span<const Hash32> hashes);
    void send_hash_reject(const wire::HashRequest& req);
    // The handshake settled on the v2 info hash (v2-only torrent, or a hybrid
    // connection upgraded per BEP 52): hash requests may be sent.
    bool v2_connection() const;
    size_t send_queue_bytes() const;

    // State for choking, diagnostics and the UI.
    u64 key() const { return key_; }
    const Endpoint& endpoint() const { return ep_; }
    bool outgoing() const { return opts_.outgoing; }
    bool active() const { return state_ == State::active; }
    bool am_choking() const { return am_choking_; }
    bool am_interested() const { return am_interested_; }
    bool peer_choking() const { return peer_choking_; }
    bool peer_interested() const { return peer_interested_; }
    bool is_seed() const { return seed_; }
    bool snubbed() const { return snubbed_; }
    bool encrypted() const { return encrypted_; }
    bool is_utp() const { return transport_ && transport_->is_utp(); }
    bool optimistic() const { return optimistic_; }
    void set_optimistic(bool o) { optimistic_ = o; }
    bool supports_metadata() const { return ext_metadata_ != 0 && metadata_size_ > 0; }
    u64 metadata_size() const { return metadata_size_; }
    bool upload_only() const { return upload_only_; }
    const Bitfield& has() const { return has_; }
    float progress() const;
    double down_rate() const { return down_.smooth(); }
    double up_rate() const { return up_.smooth(); }
    u64 downloaded() const { return down_.total(); }
    u64 uploaded() const { return up_.total(); }
    const std::string& client() const { return client_; }
    PeerSource source() const { return opts_.source; }
    i64 seconds_connected(TimePoint now) const;
    i64 seconds_since_unchoked(TimePoint now) const;
    size_t requests_out() const { return requests_.size(); }
    int rtt_ms() const { return transport_ ? transport_->rtt_ms() : -1; }
    bool ever_sent_payload() const { return down_.total() > 0; }
    const std::string& close_reason() const { return close_reason_; }
    std::vector<wire::PeerId> hashfail_ids() const;

private:
    enum class State : u8 { encrypting, handshake, active };
    struct Out {
        wire::BlockRef b;
        TimePoint sent;
    };
    struct In {
        u32 piece, begin, length;
    };

    void on_transport_data(ByteSpan data);
    void on_plain(ByteSpan data);
    void process_messages();
    void handle(const wire::Message& m);
    void on_handshake_info_hash(const Hash20& ih);
    void on_handshake_complete();
    void send_handshake();
    void send_extended_handshake();
    void send_bitfield();
    void on_extended(const wire::Message& m);
    void on_piece(const wire::Message& m);
    void on_request(const wire::Message& m);
    void serve_uploads();
    void send(Bytes data);
    void send_raw(Bytes data);
    void charge_download(size_t n);
    void abort_all_requests();
    bool torrent_ready() const;

    Session& session_;
    Torrent* torrent_;
    std::unique_ptr<Transport> transport_;
    Endpoint ep_;
    Options opts_;
    u64 key_;
    State state_ = State::handshake;
    bool closed_ = false;
    std::string close_reason_;
    std::shared_ptr<bool> alive_;

    // Encryption
    std::unique_ptr<wire::mse::Initiator> mse_out_;
    std::unique_ptr<wire::mse::Responder> mse_in_;
    bool detecting_ = false;  // incoming: deciding plaintext vs MSE
    Bytes detect_buf_;
    std::optional<wire::mse::Rc4> enc_, dec_;
    bool encrypted_ = false;

    wire::Parser parser_;
    bool sent_handshake_ = false;
    Hash20 info_hash_;  // the hash used in the handshake (v1, or truncated v2)

    // Protocol state
    bool am_choking_ = true, am_interested_ = false, peer_choking_ = true, peer_interested_ = false;
    bool fast_ = false, ext_ = false, dht_ = false, v2_ = false;
    bool seed_ = false, have_all_ = false, upload_only_ = false, snubbed_ = false, optimistic_ = false;
    bool got_bitfield_ = false, counted_availability_ = false;
    Bitfield has_;
    std::vector<u32> pending_haves_;  // haves received before metadata
    std::string client_;
    u8 ext_metadata_ = 0, ext_pex_ = 0, ext_upload_only_ = 0, ext_donthave_ = 0, ext_holepunch_ = 0;
    u64 metadata_size_ = 0;
    u32 their_reqq_ = 250;
    std::vector<u32> allowed_fast_in_;   // pieces they allow us to request while choked
    std::vector<u32> suggested_;
    std::vector<Endpoint> pex_sent_;

    // Requests we sent
    std::vector<Out> requests_;
    TimePoint last_piece_{};
    // Requests we received
    std::deque<In> uploads_;
    int disk_reads_in_flight_ = 0;
    bool waiting_upload_quota_ = false;
    bool upload_prepaid_ = false;  // quota for the head upload request was granted while waiting
    bool waiting_download_quota_ = false;

    RateMeter down_{5}, up_{5};
    TimePoint connected_at_{}, unchoked_at_{}, last_recv_{}, last_send_{};
    i64 last_rate_tick_ = 0;
};

}  // namespace mn::engine
