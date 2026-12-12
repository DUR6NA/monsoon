// One torrent: metadata, the piece picker, storage, peers, trackers, DHT/LSD/
// PEX discovery, choking, completion, and the facts behind its health.
#pragma once

#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

#include "base/bitfield.hpp"
#include "engine/metainfo.hpp"
#include "engine/model.hpp"
#include "engine/peer_list.hpp"
#include "engine/ratelimit.hpp"
#include "engine/resume.hpp"
#include "engine/stats.hpp"
#include "storage/disk_io.hpp"
#include "storage/file_layout.hpp"
#include "wire/extensions.hpp"
#include "wire/parser.hpp"
#include "wire/picker.hpp"

namespace mn::tracker {
class TrackerManager;
}
namespace mn::storage::merkle {
class MerkleTree;
}

namespace mn::engine {

class Session;
class Peer;
class WebSeed;
struct HashTransferState;

struct TorrentParams {
    InfoHashes hashes;
    std::shared_ptr<TorrentInfo> info;  // null for magnets until metadata arrives
    std::string name;
    std::string save_path;
    std::vector<std::vector<std::string>> trackers;  // tiers (magnet trackers: one per tier)
    std::vector<std::string> web_seeds;
    std::vector<Endpoint> peers;
    std::vector<int> select_only;      // magnet so=
    std::vector<u8> file_priorities;
    bool paused = false;
    bool sequential = false;
    std::string category;
    std::optional<ResumeData> resume;
    i64 added_time = 0;
    int queue_position = 0;
};

class Torrent {
public:
    Torrent(Session& session, TorrentParams params);
    ~Torrent();
    Torrent(const Torrent&) = delete;
    Torrent& operator=(const Torrent&) = delete;

    // Identity and metadata
    TorrentId id() const { return hashes_.id(); }
    const InfoHashes& info_hashes() const { return hashes_; }
    Hash20 handshake_hash() const { return hashes_.v1 ? *hashes_.v1 : hashes_.v2_truncated(); }
    bool matches_handshake(const Hash20& h) const;
    bool has_metadata() const { return info_ != nullptr; }
    const std::shared_ptr<TorrentInfo>& info() const { return info_; }
    const std::shared_ptr<storage::FileLayout>& layout() const { return layout_; }
    const std::string& name() const { return name_; }
    u32 num_pieces() const { return info_ ? info_->num_pieces() : 0; }
    u32 piece_size(u32 piece) const { return info_ ? info_->piece_size(piece) : 0; }
    u64 metadata_size() const { return info_ ? info_->info_bytes().size() : 0; }
    const std::string& metadata_bytes() const;
    bool is_private() const { return private_; }
    bool is_seeding() const { return info_ && picker_.num_wanted_left() == 0; }
    bool is_complete() const { return info_ && picker_.num_have() == picker_.num_pieces(); }
    bool is_paused_or_seeding() const { return !running_ || is_seeding(); }
    bool sequential() const { return sequential_; }
    std::span<const wire::PieceRange> deadlines() const { return deadlines_; }
    wire::Picker& picker() { return picker_; }
    const Bitfield& have() const { return picker_.have_bitfield(); }
    std::vector<RateLimiter::Id> download_path() const;
    std::vector<RateLimiter::Id> upload_path() const;
    bool upload_disabled() const { return !running_; }

    // Lifecycle, driven by the session (queue manager) and the user.
    void set_active(bool active);     // queue decision: run networking or not
    bool active() const { return active_; }
    void pause();
    void resume();
    void force_start();
    void recheck();
    void reannounce(bool force = true);
    void remove(bool delete_files, std::function<void()> done);
    void set_file_priorities(std::vector<u8> prios);
    void set_sequential(bool on) { sequential_ = on; dirty_ = true; }
    void stream_file(int file_index);
    void set_limits(i64 down, i64 up);
    void move_storage(const std::string& path);
    void add_trackers(const std::vector<std::string>& urls, bool auto_added);
    void set_category(std::string c) { category_ = std::move(c); dirty_ = true; }
    void apply_fix(FixKind fix);
    void on_settings_changed();
    void on_network_changed();
    void tick(TimePoint now);

    // Queue facts
    bool user_paused() const { return user_paused_; }
    bool force_started() const { return force_started_; }
    bool wants_download() const { return !info_ || picker_.num_wanted_left() > 0; }
    bool stalled(TimePoint now) const;
    bool errored() const { return !error_.empty(); }
    bool checking() const { return checking_; }
    int queue_position() const { return queue_position_; }
    void set_queue_position(int p) { queue_position_ = p; dirty_ = true; }

    // Peers
    Peer* adopt(std::unique_ptr<Peer> p);
    bool on_peer_connected(Peer& p);
    void on_peer_disconnected(Peer& p, FailReason why, bool was_active);
    void on_connect_failed(const Endpoint& ep, FailReason why);
    void add_peers(const std::vector<Endpoint>& eps, PeerSource src);
    void on_block(Peer& p, wire::BlockRef b, ByteSpan data, bool requested);
    // Web seeds (web_seed.cpp): a block from the seed `who`; true if accepted.
    bool on_web_seed_block(wire::PeerId who, wire::BlockRef b, ByteSpan data);
    void read_block(u32 piece, u32 begin, u32 len, std::function<void(Error, Bytes)> cb);
    void count_upload(u64 n);
    void on_extended_handshake(Peer& p, const wire::ExtendedHandshake& h);
    void on_metadata_piece(Peer& p, u32 piece, u64 total, ByteSpan data);
    void on_metadata_reject(Peer& p, u32 piece);
    void on_pex(Peer& p, const wire::PexMessage& m);
    void on_hash_message(Peer& p, const wire::Message& m);
    size_t num_peers() const;
    // Peers unchoking us that we want data from (updated every second).
    int downloading_peers() const { return downloading_peers_; }
    i64 own_down_limit() const { return down_limit_; }
    void drop_utp_peers();  // the uTP context is going away (network change)
    void drop_peers(std::string_view reason);  // e.g. proxy settings changed

    // Snapshot & persistence
    TorrentRow row(TimePoint now) const;
    TorrentDetail detail(TimePoint now) const;
    SwarmFacts facts(TimePoint now) const;
    ResumeData resume_data() const;
    bool dirty() const { return dirty_; }
    void clear_dirty() { dirty_ = false; }
    std::string save_path() const { return save_path_; }
    std::string file_path(int index) const;

private:
    void init_metadata(std::shared_ptr<TorrentInfo> info, bool from_magnet);
    void compute_piece_priorities();
    void start_networking();
    void stop_networking(bool user_pause);
    void start_check(bool full);
    void on_piece_complete(u32 piece);
    void on_hash_result(u32 piece, Error err, const Hash20& v1, const std::vector<Hash32>& v2);
    void apply_hash_verdict(u32 piece, bool ok);  // passed: announce; failed: re-download, penalize senders
    void on_finished();
    void set_error(std::string msg, bool disk);
    void connect_more(TimePoint now);
    void choke_round(TimePoint now);
    void pex_round(TimePoint now);
    void metadata_round(TimePoint now);
    void sweep_peers();
    void update_stream();  // recompute deadlines_ for the streamed file
    u32 stream_head_pieces() const;
    Activity activity() const;
    void record_failure(FailReason why, TimePoint now);
    bool store_block(wire::PeerId who, const Peer* from, wire::BlockRef b, ByteSpan data);
    // Web seeds (defined in web_seed.cpp).
    void start_web_seeds();
    void stop_web_seeds();
    void web_seeds_hash_failed(u32 piece, const std::vector<wire::PeerId>& who);
    void web_seed_facts(SwarmFacts& f) const;
    void web_seed_rows(TorrentDetail& d, TimePoint now) const;
    // BEP 52 hash transfer (defined in torrent_hashes.cpp).
    void start_hash_transfer();         // metadata known: plan piece-layer requests if layers are missing
    void hash_round(TimePoint now);     // send, spread and time out piece-layer requests
    void retry_hash_transfer();         // FixKind::fetch_piece_layers
    const std::vector<Hash32>* known_piece_layer(size_t file_index) const;  // from the .torrent or fetched
    bool defer_v2_verdict(u32 piece, size_t file_index, const std::vector<Hash32>& block_hashes);
    void settle_deferred_pieces(size_t file_index);
    void install_piece_layers();
    void hash_transfer_on_check();
    void hash_transfer_facts(SwarmFacts& f, TimePoint now) const;
    void serve_hash_request(Peer& p, const wire::HashRequest& req);
    void answer_block_hash_request(Peer& p, const wire::HashRequest& req, size_t file_index, u32 piece,
                                   const std::vector<Hash32>& block_hashes);
    const storage::merkle::MerkleTree* piece_layer_tree(size_t file_index);
    std::string announce_hash_hex() const;

    Session& session_;
    InfoHashes hashes_;
    std::shared_ptr<TorrentInfo> info_;
    std::shared_ptr<storage::FileLayout> layout_;
    std::string name_;
    std::string save_path_;
    std::string category_;
    bool private_ = false;
    wire::Picker picker_;
    storage::StorageId storage_ = 0;
    bool has_storage_ = false;
    std::vector<u8> file_prios_;
    std::vector<wire::PieceRange> deadlines_;
    int stream_file_ = -1;  // file being played while downloading
    bool sequential_ = false;

    std::unordered_map<u64, std::unique_ptr<Peer>> peers_;
    std::unordered_map<u64, Endpoint> contributors_;  // peer key -> endpoint, for hash-failure bans
    PeerList peer_list_;
    std::unique_ptr<tracker::TrackerManager> trackers_;
    std::vector<std::string> web_seeds_;
    std::vector<std::unique_ptr<WebSeed>> web_seed_conns_;  // while networking runs (after picker_: destroyed first)

    // State
    bool active_ = false;       // allowed to run by the queue
    bool running_ = false;      // networking started
    bool user_paused_ = false;
    bool force_started_ = false;
    bool checking_ = false;
    float check_progress_ = 0;
    bool needs_check_ = false;
    bool finished_once_ = false;
    bool moving_ = false;
    bool removing_ = false;  // writes aborted by the removal are expected
    std::string error_;
    bool error_disk_ = false;
    int retry_count_ = 0;
    TimePoint retry_at_{};
    bool dirty_ = true;
    int queue_position_ = 0;
    i64 added_time_ = 0, completed_time_ = 0;
    i64 active_seconds_ = 0, seeding_seconds_ = 0;
    bool seed_goal_reached_ = false;
    int boost_rounds_ = 0;
    TimePoint last_boost_{}, last_reannounce_{}, last_dht_{}, next_dht_{}, started_at_{}, last_payload_{};
    TimePoint metadata_started_{};
    i64 down_limit_ = 0, up_limit_ = 0;
    int downloading_peers_ = 0;
    RateLimiter::Id down_channel_ = 0, up_channel_ = 0;
    int max_connections_ = 0;
    int upload_slots_ = 8;
    u64 optimistic_ = 0;
    TimePoint last_choke_{}, last_optimistic_{}, last_pex_{};

    // Stats
    RateMeter down_{5}, up_{5};
    History down_hist_{300}, up_hist_{300};
    u64 total_down_ = 0, total_up_ = 0;  // payload, all time
    u64 failed_bytes_ = 0;
    int peers_banned_ = 0;
    double peak_rate_ = 0;
    struct Fail {
        TimePoint at;
        FailReason why;
    };
    std::deque<Fail> fails_;
    std::deque<TimePoint> attempts_;

    // Metadata download (magnets)
    struct MetaPiece {
        Bytes data;
        bool have = false;
        u64 requested_from = 0;
        TimePoint requested_at{};
    };
    std::vector<MetaPiece> meta_;
    u64 meta_size_ = 0;
    std::string meta_name_;

    // BEP 52 hash transfer (torrent_hashes.hpp); null until needed.
    std::unique_ptr<HashTransferState> v2_;
};

}  // namespace mn::engine
