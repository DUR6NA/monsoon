// Swarm Doctor: explains in plain language why a torrent is slow (or why it's
// healthy) and proposes one-click fixes.
//
// `diagnose()` is a pure function over `SwarmFacts`, a flat set of measured
// facts the engine collects for each torrent every second. Keeping it pure makes
// every rule unit-testable with synthetic swarms.
#pragma once

#include <string>
#include <vector>

#include "base/types.hpp"

namespace mn::engine {

enum class Severity : u8 { good, info, warning, problem };

// Where in the pipeline the bottleneck sits. The UI draws the swarm funnel
// (found -> connected -> have what you need -> sending to you -> your disk)
// and highlights this stage.
enum class Stage : u8 { none, discovery, connection, exchange, transfer, local };

enum class Reachability : u8 { unknown, open, firewalled };

enum class FixKind : u8 {
    none,
    resume,
    force_start,
    add_trackers,
    reannounce,
    raise_connection_limit,
    remove_download_limit,
    raise_upload_limit,
    disable_alt_speed,
    enable_port_mapping,
    retry_error,
    recheck,
    change_location,
    enable_dht,
    open_network_settings,
    fetch_piece_layers,
};

struct Finding {
    std::string id;       // stable rule id, e.g. "no-seeds-incomplete"
    Severity severity = Severity::info;
    Stage stage = Stage::none;
    std::string title;    // one line, plain language
    std::string detail;   // explanation with the numbers behind it
    FixKind fix = FixKind::none;
    std::string fix_label;
    int impact = 0;       // higher = more important; used for ordering
};

struct Funnel {
    int found = 0;          // peers known from all sources
    int connected = 0;      // peers we're connected to
    int have_needed = 0;    // connected peers that have pieces we still need
    int sending = 0;        // peers currently sending us data
    double rate = 0;        // our download rate (bytes/s)
    double rate_cap = 0;    // effective limit (0 = none)
};

struct Health {
    Severity level = Severity::good;
    Stage bottleneck = Stage::none;
    std::string headline;   // "Stalled: nobody has the last 12%"
    std::string subline;    // short supporting detail for list rows
    std::vector<Finding> findings;  // most important first
    Funnel funnel;
};

enum class Activity : u8 {
    paused,
    queued,
    checking,
    metadata,
    downloading,
    seeding,
    finished,  // complete and not seeding (stopped by goal or by user)
    moving,
    error,
};

// Everything the doctor looks at. -1 means "unknown" for counts.
struct SwarmFacts {
    Activity activity = Activity::downloading;
    bool is_private = false;
    bool has_metadata = true;
    float progress = 0;                 // 0..1 of wanted bytes
    float check_progress = 0;
    i64 seconds_active = 0;             // since started/resumed
    i64 seconds_since_payload = -1;     // since we last received payload; -1 never
    i64 seconds_fetching_metadata = 0;
    std::string error;                  // torrent error message, empty if none
    bool error_is_disk = false;
    int queue_position = -1;

    // Rates (bytes/s) and limits (0 = unlimited).
    double down_rate = 0;
    double up_rate = 0;
    double down_rate_peak_recent = 0;   // best 10 s average over the last 10 min
    i64 down_limit = 0;                 // effective (min of torrent and global)
    i64 up_limit = 0;
    bool down_limit_is_global = true;
    bool alt_speed_active = false;
    int peers_waiting_down_quota = 0;   // peers blocked by the download rate limiter
    int peers_waiting_up_quota = 0;

    // Discovery.
    int trackers_total = 0;
    int trackers_working = 0;
    int trackers_failing = 0;
    std::string tracker_error_sample;   // most informative tracker error
    int swarm_seeds = -1;               // best estimate from trackers / DHT scrape
    int swarm_leechers = -1;
    bool dht_enabled = true;            // for this torrent (off for private)
    int dht_nodes = 0;
    bool pex_enabled = true;
    bool lsd_enabled = true;
    int peers_known = 0;                // peer list size
    int connect_candidates = 0;         // known peers we could still try
    int sources_tracker = 0, sources_dht = 0, sources_pex = 0, sources_lsd = 0, sources_incoming = 0;
    int web_seeds = 0;
    int web_seeds_failing = 0;
    bool auto_trackers_added = false;

    // Connectivity (recent window, ~5 min).
    int connect_attempts = 0;
    int connect_timeouts = 0;
    int connect_refused = 0;
    int connect_other_failures = 0;
    int handshake_failures = 0;
    int encryption_mismatch = 0;        // peers dropped because of our encryption policy
    int peers_connected = 0;
    int seeds_connected = 0;
    int connection_limit = 0;           // effective for this torrent
    bool global_connection_limit_hit = false;

    // Peer exchange state (among connected peers).
    int peers_with_needed = 0;          // they have pieces we still want
    int peers_unchoking_us = 0;         // of those, how many unchoked us
    int peers_sending = 0;              // payload rate > 0
    int peers_snubbed = 0;
    int peers_interested_in_us = 0;     // for seeding
    int peers_we_unchoke = 0;

    // Availability.
    u64 bytes_remaining = 0;            // wanted bytes we still lack
    u64 bytes_unavailable = 0;          // of those, held by no connected peer
    float distributed_copies = -1;      // -1 unknown

    // Local machine.
    bool disk_bound = false;
    double disk_write_ms_p95 = 0;
    int peers_waiting_on_disk = 0;
    u64 hash_failed_bytes = 0;
    int peers_banned = 0;
    u64 free_space = 0;                 // on the save volume (0 = unknown)

    // BEP 52 piece layers (v2/hybrid torrents opened from a magnet link have
    // to fetch them from peers before v2 pieces can be verified).
    bool fetching_piece_layers = false;
    int piece_layer_files_total = 0;
    int piece_layer_files_done = 0;
    u64 piece_layer_hashes_total = 0;
    u64 piece_layer_hashes_done = 0;
    int piece_layer_requests = 0;       // hash requests outstanding
    int piece_layer_refusals = 0;       // rejected, timed out or invalid replies so far
    int v2_peers = 0;                   // connected peers that can send hashes (v2 connections)
    u32 pieces_awaiting_layers = 0;     // downloaded pieces waiting for their hashes
    i64 seconds_fetching_piece_layers = 0;
    i64 seconds_since_piece_layer_progress = 0;  // since the last verified answer (or the start)

    // Session-wide network facts.
    Reachability reachability = Reachability::unknown;
    bool listen_ok = true;
    std::string listen_error;
    u16 listen_port = 0;
    bool port_mapping_enabled = true;
    bool port_mapped = false;
    std::string port_mapping_error;
    bool network_down = false;
    bool vpn_binding_down = false;      // bound to an interface that went away
    std::string proxy_error;            // the proxy keeps failing (empty when fine or unused)
    i64 session_uptime = 0;

    // Queue.
    int active_download_slots = 0;
    int active_downloads = 0;
};

Health diagnose(const SwarmFacts& f);

// Short status text for a torrent list row, e.g. "Downloading · 42 peers".
std::string activity_label(Activity a);

}  // namespace mn::engine
