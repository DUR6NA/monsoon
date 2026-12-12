// TrackerManager: all trackers of one torrent.
//
// Owns the tracker list (BEP 12 tiers), decides when to announce and scrape,
// sequences events (started / completed exactly once / stopped), backs off on
// failures, and keeps a per-tracker status that explains in plain language
// what each tracker is doing ("Could not resolve host", "Tracker returned
// HTTP 503 (Service Unavailable)", "Unregistered torrent"...).
//
// It performs no IO itself: HTTP, DNS and the shared UDP tracker client come
// from a TrackerIo implemented by the engine. Everything runs on the network
// thread.
//
// Callback rules (see docs/ARCHITECTURE.md): the manager's callbacks
// (on_peers, on_external_ip, on_status_changed, on_stopped) are only invoked
// from tick() and from IO completions, never from inside the public calls that
// change state, and never after destruction. Callbacks may call back into the
// manager (indices may change; use TrackerStatus::id for stable identity).
#pragma once

#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "base/error.hpp"
#include "base/hash.hpp"
#include "base/url.hpp"
#include "tracker/types.hpp"

namespace mn::tracker {

class UdpTrackerClient;
class TrackerPool;

// Network access for TrackerManager, implemented by the engine with mn::net.
class TrackerIo {
public:
    virtual ~TrackerIo() = default;

    // `err` reports transport failures (dns_failure, timed_out,
    // connection_refused, tls_error...). Any HTTP status is a transport
    // success: err is ok and `status` is set (the body is kept for non-200
    // statuses too, since trackers put bencoded failure reasons there).
    using HttpCallback = std::function<void(const Error& err, int status, std::string body)>;
    using ResolveCallback = std::function<void(const Error& err, std::vector<Endpoint> endpoints)>;

    // HTTP(S) GET of a tracker URL. The implementation follows up to 5
    // redirects, may send "Accept-Encoding: gzip" (and must then decode), caps
    // the body at kMaxTrackerResponse, and honours the proxy settings.
    // Contract: never invokes `cb` synchronously from inside http_get, and
    // never after cancel_http(id). Returns a non-zero id.
    virtual u64 http_get(const std::string& url, Millis timeout, HttpCallback cb) = 0;
    virtual void cancel_http(u64 id) = 0;

    // Resolves `host` (a name or an IP literal) to endpoints with `port`
    // filled in. Same callback contract as http_get.
    virtual u64 resolve(const std::string& host, u16 port, ResolveCallback cb) = 0;
    virtual void cancel_resolve(u64 id) = 0;

    // The session's shared UDP tracker client.
    virtual UdpTrackerClient& udp() = 0;
    // Address families the UDP socket(s) can currently reach. With both,
    // UDP trackers are announced over IPv4 and IPv6 (BEP 15 returns peers of
    // the family the announce arrived over).
    virtual bool udp_ipv4() const { return true; }
    virtual bool udp_ipv6() const { return false; }

    virtual TimePoint now() const { return Clock::now(); }
    // Wall-clock seconds since the Unix epoch (TrackerPool statistics).
    virtual i64 unix_now() const;
};

enum class TrackerSource : u8 { torrent_file, magnet, user, auto_added };
const char* tracker_source_name(TrackerSource s);

enum class TrackerState : u8 {
    not_contacted,  // never announced (or standby in tier mode)
    updating,       // announce in flight
    working,        // last announce succeeded
    warning,        // last announce succeeded with a warning message
    error,          // tracker refused, unreachable, or sent garbage
    timed_out,      // no answer
    disabled,       // disabled by the user, or an unsupported protocol
};
const char* tracker_state_name(TrackerState s);

enum class AnnounceMode : u8 {
    all_trackers,  // announce to every tracker in parallel (default: more peers sooner)
    one_per_tier,  // BEP 12 within each tier, every tier in parallel
    bep12,         // strict BEP 12: one working tracker overall, tiers in order
};

struct TrackerStatus {
    u32 id = 0;  // stable for the lifetime of the manager
    std::string url;
    int tier = 0;
    TrackerSource source = TrackerSource::torrent_file;
    Protocol protocol = Protocol::http;
    TrackerState state = TrackerState::not_contacted;
    std::string message;          // plain language; empty when there is nothing to say
    i64 seeds = -1;               // -1 = unknown (from announce or scrape, whichever is newer)
    i64 leechers = -1;
    i64 downloaded = -1;
    i64 peers_returned_last = -1;  // -1 = no successful announce yet
    u64 total_peers_returned = 0;
    int fails = 0;                 // consecutive failed announces
    std::optional<TimePoint> last_announce;   // last finished announce, success or not
    std::optional<TimePoint> last_success;
    std::optional<TimePoint> next_announce;   // nullopt: nothing scheduled (stopped/disabled/standby)
    std::optional<TimePoint> min_next_announce;  // earliest a non-forced re-announce may happen
    std::optional<Millis> last_response_time;
    Seconds interval{0};
    Seconds min_interval{0};
    std::optional<TimePoint> last_scrape;
    std::string scrape_message;    // why scrape failed / is unsupported
    bool scrape_supported = true;
    bool updating = false;
    bool scraping = false;
    bool enabled = true;
    bool standby = false;          // not used right now because another tracker of its tier works
};

struct TrackerSummary {
    i64 best_seeds = -1;
    i64 best_leechers = -1;
    i64 best_downloaded = -1;
    int total = 0;
    int enabled = 0;
    int working = 0;   // working or warning
    int failing = 0;   // error or timed_out
    int updating = 0;
    bool any_working = false;
    // One line for the UI / diagnostics, e.g. "3 of 5 trackers working",
    // "All 4 trackers failing (last error: Connection timed out)",
    // "No trackers: peers come from DHT, PEX and LSD only".
    std::string message;
};

// What the torrent reports with every announce. `left` is what BEP 3 means
// (bytes still needed to become a seed).
struct AnnounceStats {
    u64 uploaded = 0;
    u64 downloaded = 0;
    u64 left = 0;
    u64 corrupt = 0;
    u64 redundant = 0;
};

struct TrackerEntry {
    std::string url;
    int tier = 0;
    TrackerSource source = TrackerSource::torrent_file;
};

struct TrackerManagerConfig {
    InfoHashes info_hashes;
    Hash20 peer_id;
    u16 listen_port = 0;
    u32 key = 0;                       // 0: pick a random one
    bool private_torrent = false;      // BEP 27: never auto-add, never report to the pool
    AnnounceMode mode = AnnounceMode::all_trackers;
    bool announce_v2_hash = true;      // hybrid torrents: also announce the truncated v2 hash
    bool supportcrypto = false;
    bool requirecrypto = false;
    std::optional<IpAddress> announce_ipv4;  // BEP 7 ipv4=/ipv6= for HTTP trackers
    std::optional<IpAddress> announce_ipv6;

    int numwant = 200;                 // libtorrent's default; trackers cap it anyway
    int numwant_starving = 400;
    Seconds default_interval{1800};    // when the tracker sends none
    Seconds min_interval_floor{60};    // never announce more often than this, whatever the tracker says
    Seconds max_interval{4 * 3600};    // cap on absurd intervals
    Seconds default_min_interval{60};  // force_reannounce gap when the tracker sends no "min interval"
    Seconds starving_interval{600};    // re-announce period while starving (still >= min interval)
    Seconds retry_base{30};            // first retry after a failure; doubles per failure
    Seconds retry_cap{3600};
    // Periodic scrape keeps swarm sizes fresh for trackers whose announces do
    // not report them (standby trackers, trackers without counts, stopped
    // torrents when scrape_when_stopped). scrape() always works on demand.
    bool periodic_scrape = true;
    Seconds scrape_interval{1800};
    bool scrape_when_stopped = false;  // e.g. queued torrents, so the UI shows swarm sizes
    Millis http_timeout{30000};
    Millis stopped_timeout{5000};      // event=stopped must not delay shutdown
    Millis announce_timeout{75000};    // safety net over DNS + transport timeouts
    Seconds dns_ttl{1800};             // UDP trackers: re-resolve after this

    // Automatic peer discovery for public torrents.
    bool auto_add_trackers = true;
    Seconds auto_add_after{300};       // starving this long before adding trackers
    Seconds auto_add_cooldown{3600};
    size_t auto_add_count = 8;
    size_t auto_add_max_total = 24;
};

class TrackerManager {
public:
    TrackerManager(TrackerIo& io, TrackerManagerConfig cfg, TrackerPool* pool = nullptr);
    ~TrackerManager();
    TrackerManager(const TrackerManager&) = delete;
    TrackerManager& operator=(const TrackerManager&) = delete;

    // --- callbacks ----------------------------------------------------------------
    std::function<AnnounceStats()> stats;  // queried for every announce
    std::function<void(std::vector<Endpoint> peers, size_t tracker_index)> on_peers;
    std::function<void(const IpAddress& ip)> on_external_ip;
    // `tracker_index` is SIZE_MAX when the list itself changed.
    std::function<void(size_t tracker_index)> on_status_changed;
    std::function<void()> on_stopped;  // all event=stopped announces finished (or timed out)

    // --- tracker list -----------------------------------------------------------
    // Adds a tracker at the end of `tier`. Duplicates (same normalised URL)
    // are refused with Errc::invalid_argument and *index set to the existing
    // one. auto_added sources are refused for private torrents. Unsupported
    // protocols (ws://, wss://...) are added disabled with an explanation.
    Error add_tracker(std::string_view url, int tier, TrackerSource source, size_t* index = nullptr);
    // A torrent's announce-list: tiers in order, trackers shuffled within each
    // tier (BEP 12). Returns the number added.
    size_t add_tiers(const std::vector<std::vector<std::string>>& tiers, TrackerSource source);
    // Appends trackers to a new last tier with source auto_added (public
    // torrents only). Returns the number added.
    size_t auto_add(std::span<const std::string> urls, TimePoint now);
    Error remove_tracker(size_t index);
    Error replace_tracker(size_t index, std::string_view new_url);  // keeps tier and source
    void replace_all(const std::vector<TrackerEntry>& entries);     // keeps state of surviving URLs
    Error set_enabled(size_t index, bool enabled);
    // Turning a torrent private removes auto-added trackers.
    void set_private(bool is_private);
    bool is_private() const { return cfg_.private_torrent; }
    std::optional<size_t> find(std::string_view url) const;
    std::optional<size_t> index_of(u32 id) const;
    size_t size() const { return trackers_.size(); }

    // --- lifecycle ----------------------------------------------------------------
    void start(TimePoint now);
    // Sends event=stopped to every tracker that knows us, cancels everything
    // else and stops scheduling. on_stopped fires when those announces finish.
    void stop(TimePoint now);
    bool started() const { return started_; }
    bool stopping() const { return stopping_ > 0; }
    // The torrent finished downloading: trackers that saw us as a leecher get
    // event=completed once (and only once per tracker).
    void set_complete(bool complete, TimePoint now);
    // Ask for more peers and re-announce sooner (never below min interval).
    void set_starving(bool starving, TimePoint now);
    void set_listen_port(u16 port, TimePoint now);
    void set_announce_mode(AnnounceMode mode);
    // Re-announce now. Respects each tracker's min interval unless `ignore_min_interval`.
    void force_reannounce(TimePoint now, bool ignore_min_interval = false,
                          std::optional<size_t> index = std::nullopt);
    // Scrape now (all trackers, or one).
    void scrape(TimePoint now, std::optional<size_t> index = std::nullopt);

    void tick(TimePoint now);
    std::optional<TimePoint> next_wakeup() const;

    // --- status -------------------------------------------------------------------
    std::vector<TrackerStatus> status() const;
    TrackerStatus status(size_t index) const;
    TrackerSummary summary() const;
    const TrackerManagerConfig& config() const { return cfg_; }

private:
    struct Tracker;
    struct Round;

    Tracker* by_id(u32 id);
    Error insert_tracker(std::string_view url, int tier, TrackerSource source, size_t* index, bool notify);
    std::vector<bool> selection() const;
    bool eligible(const Tracker& t) const;
    Event next_event(const Tracker& t) const;
    AnnounceRequest make_request(const Tracker& t, Event ev, const AnnounceStats& st) const;
    std::vector<Hash20> announce_hashes() const;
    void launch_due(TimePoint now);
    void start_announce(Tracker& t, Event ev, TimePoint now);
    void send_udp_round(u32 id, u64 gen, TimePoint now);
    struct SubOutcome {
        Error transport;          // DNS / connect / timeout failures
        int http_status = 0;      // non-200 statuses without a bencoded failure reason
        std::string parse_error;  // non-empty: 200 OK but not a tracker response
        AnnounceResponse resp;
    };
    void on_sub_result(u32 id, u64 gen, size_t sub, SubOutcome o);
    void finish_round(u32 id, TimePoint now);
    void expire_rounds(TimePoint now);
    void abort_round(Tracker& t);
    void start_scrape(Tracker& t, TimePoint now);
    void send_udp_scrape(u32 id, u64 gen, TimePoint now);
    void on_scrape_result(u32 id, u64 gen, SubOutcome o, const ScrapeResponse& resp);
    void abort_scrape(Tracker& t);
    void schedule_after_success(Tracker& t, const AnnounceResponse& r, TimePoint now);
    void schedule_after_failure(Tracker& t, std::optional<i64> retry_in, i64 min_interval, TimePoint now);
    Seconds starving_delay(const Tracker& t) const;
    void maybe_auto_add(TimePoint now);
    void promote(size_t index);
    void mark_dirty(u32 id);
    void flush_notifications();
    void stopped_round_done();
    std::vector<std::string> current_urls() const;
    TrackerStatus make_status(const Tracker& t, bool standby) const;

    TrackerIo& io_;
    TrackerManagerConfig cfg_;
    TrackerPool* pool_;
    std::vector<std::unique_ptr<Tracker>> trackers_;
    std::shared_ptr<int> alive_;  // weak_ptr guard captured by IO callbacks
    u32 next_tracker_id_ = 1;
    u64 next_gen_ = 1;
    bool started_ = false;
    bool complete_ = false;
    bool starving_ = false;
    std::optional<TimePoint> starving_since_;
    std::optional<TimePoint> last_auto_add_;
    int stopping_ = 0;
    bool stopped_notify_ = false;
    bool list_dirty_ = false;
    std::vector<u32> dirty_;
};

}  // namespace mn::tracker
