// The engine session: owns the network thread, sockets, DHT, trackers, LSD,
// port mapping, disk I/O, rate limiters, torrents, persistence and the
// published snapshot. Implements engine::Client for the UI (and MCP).
#pragma once

#include <atomic>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "engine/transport.hpp"
#include "engine/client.hpp"
#include "engine/ip_filter.hpp"
#include "engine/magnet.hpp"
#include "engine/metainfo.hpp"
#include "engine/peer_list.hpp"
#include "engine/ratelimit.hpp"
#include "engine/stats.hpp"
#include "net/proxy.hpp"

namespace mn::net {
class EventLoop;
class TcpListener;
class TcpSocket;
class UdpSocket;
class HttpClient;
class Resolver;
}  // namespace mn::net
namespace mn::dht {
class Node;
}
namespace mn::tracker {
class TrackerIo;
class TrackerPool;
class UdpTrackerClient;
class Lsd;
class PortMapper;
}  // namespace mn::tracker
namespace mn::storage {
class DiskIo;
}

namespace mn::utp {
class Stream;
}

namespace mn::engine {

class Torrent;
class Peer;

struct SessionOptions {
    std::string state_dir;             // settings, torrents and resume data live here
    std::string default_download_dir;  // used when settings have none
};

class Session final : public Client {
public:
    static std::unique_ptr<Session> create(SessionOptions opts, Error& err);
    ~Session() override;

    // --- Client (thread-safe) ---
    std::shared_ptr<const SessionSnapshot> snapshot() const override;
    void set_snapshot_listener(std::function<void()> fn) override;
    void set_focus(std::optional<TorrentId> id) override;
    AddPreview preview(const AddRequest& req) override;
    Error add(const AddRequest& req) override;
    void remove(const TorrentId& id, bool delete_files) override;
    void pause(const TorrentId& id) override;
    void resume(const TorrentId& id) override;
    void force_start(const TorrentId& id) override;
    void recheck(const TorrentId& id) override;
    void reannounce(const TorrentId& id) override;
    void pause_all() override;
    void resume_all() override;
    void queue_move(const TorrentId& id, int delta) override;
    void set_file_priorities(const TorrentId& id, std::vector<u8> priorities) override;
    void set_sequential(const TorrentId& id, bool on) override;
    void stream_file(const TorrentId& id, int file_index) override;
    void set_limits(const TorrentId& id, i64 down, i64 up) override;
    void move_storage(const TorrentId& id, std::string path) override;
    void add_trackers(const TorrentId& id, std::vector<std::string> urls) override;
    void set_category(const TorrentId& id, std::string category) override;
    void apply_fix(std::optional<TorrentId> id, FixKind fix) override;
    Settings settings() const override;
    void apply_settings(const Settings& s) override;
    void set_alt_speed(bool on) override;
    std::string export_torrent(const TorrentId& id) override;
    std::string file_path(const TorrentId& id, int file_index) override;
    Error rss_add_feed(const std::string& url) override;
    void rss_remove_feed(const std::string& url) override;
    void rss_refresh(const std::string& url) override;
    void rss_set_feed_enabled(const std::string& url, bool on) override;
    Error rss_set_rule(const RssRule& rule, const std::string& old_name) override;
    void rss_remove_rule(const std::string& name) override;
    Error rss_download(const std::string& feed_url, const std::string& item_key) override;
    int rss_download_matching(const std::string& rule_name) override;

    // --- Engine-internal (network thread only) ---
    TimePoint now() const;
    const Settings& cfg() const { return settings_; }  // network thread only
    u64 next_peer_key() { return ++peer_key_; }
    const Hash20& peer_id() const { return peer_id_; }
    u16 listen_port() const { return listen_port_; }
    bool dht_enabled() const;
    int dht_nodes() const;
    EncryptionPolicy encryption_policy() const { return settings_.encryption; }
    RateLimiter& limiter_down() { return down_lim_; }
    RateLimiter& limiter_up() { return up_lim_; }
    RateLimiter::Id global_down() const { return global_down_; }
    // Peers sending (or able to send) to us across all torrents, for sharing a download limit.
    int downloading_peers() const { return downloading_peers_; }
    int downloading_peers_ = 0;
    RateLimiter::Id global_up() const { return global_up_; }
    i64 effective_down_limit() const;
    i64 effective_up_limit() const;
    storage::DiskIo& disk() { return *disk_; }
    bool disk_throttled() const;
    tracker::TrackerIo& tracker_io();
    // Web seed HTTP: own workers; proxied when settings.proxy.trackers (see apply_http_proxy).
    // Null before start / after shutdown.
    net::HttpClient* web_seed_http();
    tracker::TrackerPool* tracker_pool() { return pool_.get(); }
    std::shared_ptr<bool> alive_token() const { return alive_; }
    std::optional<IpAddress> external_ip() const;
    void vote_external_ip(const IpAddress& ip, std::string_view source);
    bool ip_blocked(const IpAddress& ip) const;

    void count_down(u64 n) { raw_down_ += n; }
    void count_payload_down(u64 n) { down_.add(n); }
    void count_payload_up(u64 n) { up_.add(n); }
    void note_encryption_mismatch() { ++encryption_mismatches_; }

    std::optional<Hash20> find_hash_by_req2(const Hash20& req2);
    Torrent* attach_incoming(Peer* p, const Hash20& info_hash);
    void on_pending_closed(Peer* p);
    void on_incoming_peer(const Endpoint& ep);
    bool can_connect() const;
    bool connections_full() const;
    bool connect_peer(Torrent& t, const Endpoint& ep, PeerSource source, bool utp, bool encrypt);
    void post_sweep(Torrent* t);
    void add_dht_node(const Endpoint& ep);
    void dht_get_peers(Torrent& t, const Hash20& hash, bool seed);
    void lsd_add(const Hash20& h);
    void lsd_remove(const Hash20& h);
    void lsd_announce(const Hash20& h);
    void queue_changed() { queue_dirty_ = true; }
    void on_metadata_received(Torrent& t);
    void on_seed_goal(Torrent& t);
    void notice(Severity s, std::string text, std::optional<TorrentId> id = std::nullopt);
    void fill_session_facts(SwarmFacts& f) const;

    struct Impl;

private:
    explicit Session(SessionOptions opts);
    void start();
    void run_on_loop(std::function<void()> fn);
    void tick();
    void fast_tick();
    void open_network();
    void close_network();
    void on_udp(const Endpoint& from, ByteSpan data, bool v6);
    void accept_next(net::TcpListener* l);
    void connect_tcp(const TorrentId& tid, const Endpoint& ep, PeerSource source, bool encrypt);
    // The configured proxy (nullopt when off or incomplete) and whether peers use it.
    std::optional<net::ProxyConfig> proxy_config() const;
    int proxy_fail_streak_ = 0;     // proxied connects failing at the proxy, since the last success
    std::string proxy_last_error_;
    std::string proxy_error() const { return proxy_fail_streak_ >= 6 ? proxy_last_error_ : std::string(); }
    bool proxy_peers() const;
    void apply_http_proxy();
    void connect_utp(const TorrentId& tid, const Endpoint& ep, PeerSource source, bool encrypt);
    void on_utp_accept(std::shared_ptr<utp::Stream> s);
    void request_utp_flush();
    UtpHooks utp_hooks();
    void manage_queue();
    void publish_snapshot();
    void request_publish();
    void load_state();
    void save_resume(Torrent& t);
    void save_session_state();
    void save_settings();
    void apply_settings_on_loop(const Settings& s);
    void check_network();
    void check_schedule();
    void scan_watch_folder();
    void fetch_tracker_list();
    Error add_on_loop(AddRequest req, std::shared_ptr<TorrentInfo> info, std::optional<MagnetLink> magnet);
    void remove_on_loop(const TorrentId& id, bool delete_files);
    Torrent* find(const TorrentId& id);
    void with_torrent(const TorrentId& id, std::function<void(Torrent&)> fn);

    SessionOptions opts_;
    std::unique_ptr<Impl> impl_;
    std::unique_ptr<net::EventLoop> loop_;
    std::thread thread_;
    std::shared_ptr<bool> alive_;

    // Settings (written on the loop; a copy is readable from any thread)
    Settings settings_;
    mutable std::mutex settings_mu_;
    Settings settings_copy_;

    // Snapshot
    mutable std::mutex snap_mu_;
    std::shared_ptr<const SessionSnapshot> snap_;
    std::function<void()> listener_;
    std::optional<TorrentId> focus_;
    bool publish_pending_ = false;
    u64 generation_ = 0;

    // Identity / network
    Hash20 peer_id_;
    u16 listen_port_ = 0;
    std::string listen_error_;
    bool listen_ok_ = false;
    std::map<IpAddress, int> ip_votes_;
    std::optional<IpAddress> external_ip_;
    TimePoint last_incoming_{};
    TimePoint started_{};
    u64 net_fingerprint_ = 0;
    bool vpn_down_ = false;
    bool online_ = true;
    IpFilter ip_filter_;
    std::unique_ptr<RssManager> rss_;
    bool shutting_down_ = false;  // network thread: set when shutdown begins
    // For .torrent downloads, feeds and lists (anonymous mode: a generic one).
    std::string http_user_agent() const { return settings_.anonymous_mode ? "Mozilla/5.0" : "Monsoon/0.1.0"; }
    void start_rss();
    std::set<TorrentId> hold_if_unsafe_;  // unattended magnets: safety-check once metadata arrives
    bool unsafe_contents(const TorrentInfo& info, std::string& why) const;
    int encryption_mismatches_ = 0;

    // Torrents and connections
    std::map<TorrentId, std::unique_ptr<Torrent>> torrents_;
    std::vector<std::unique_ptr<Peer>> pending_;
    int half_open_ = 0;
    // Outgoing connects in flight, so shutdown can abort them (their callbacks own the sockets).
    std::unordered_map<u64, std::weak_ptr<std::unique_ptr<net::TcpSocket>>> connecting_;
    u64 next_connect_ = 0;
    std::unordered_map<u64, std::shared_ptr<utp::Stream>> utp_connecting_;  // uTP SYNs in flight
    std::unordered_set<Endpoint> no_utp_;  // peers whose uTP connect failed: use TCP
    bool utp_flush_pending_ = false;
    u64 peer_key_ = 0;
    bool queue_dirty_ = true;
    mutable std::mutex ids_mu_;
    std::set<TorrentId> ids_;  // for duplicate detection from the UI thread

    // Rate limiting and stats
    RateLimiter down_lim_, up_lim_;
    RateLimiter::Id global_down_ = 0, global_up_ = 0;
    RateMeter down_{5}, up_{5};
    History down_hist_{300}, up_hist_{300};
    u64 raw_down_ = 0;
    u64 session_down_ = 0, session_up_ = 0;
    std::deque<Notice> notices_;

    // Subsystems
    std::unique_ptr<storage::DiskIo> disk_;
    std::unique_ptr<tracker::TrackerPool> pool_;

    // Timing
    TimePoint last_fast_{};
    i64 last_wall_ = 0;
    int tick_count_ = 0;
};

// Creates the real engine for the app.
std::unique_ptr<Client> make_session_client(const std::string& state_dir, const std::string& download_dir, std::string& error);

}  // namespace mn::engine
