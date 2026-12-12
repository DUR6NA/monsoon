// The engine's published view of the world. The network thread builds an
// immutable SessionSnapshot about once a second (and immediately after user
// actions); the UI reads it without locks via shared_ptr.
#pragma once

#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "base/hash.hpp"
#include "base/types.hpp"
#include "engine/health.hpp"

namespace mn::engine {

struct RssState;

using TorrentId = Hash20;

struct TorrentRow {
    TorrentId id;
    std::string name;
    Activity activity = Activity::downloading;
    bool user_paused = false;
    bool has_metadata = true;
    bool is_private = false;
    bool sequential = false;
    bool force_started = false;
    float progress = 0;           // of wanted bytes, 0..1
    float check_progress = 0;
    u64 size = 0;                 // wanted bytes (selected files)
    u64 total_size = 0;           // whole torrent
    u64 done = 0;                 // wanted bytes we have
    double down_rate = 0;         // payload bytes/s
    double up_rate = 0;
    i64 eta = -1;                 // seconds, -1 unknown
    u64 downloaded_total = 0;     // all-time payload
    u64 uploaded_total = 0;
    double ratio = 0;
    int peers = 0;                // connected (excluding seeds)
    int seeds = 0;                // connected seeds
    int swarm_peers = -1;         // from trackers/DHT scrape
    int swarm_seeds = -1;
    float availability = -1;      // distributed copies
    int queue_position = -1;
    i64 added_time = 0;           // unix seconds
    i64 completed_time = 0;
    std::string save_path;
    std::string category;
    std::vector<std::string> tags;
    std::string error;
    Health health;
    std::vector<float> rate_history;  // last 60 s of download rate (bytes/s), oldest first
    bool safety_warning = false;
};

struct PeerRow {
    std::string address;          // "1.2.3.4:51413"
    std::string client;           // "qBittorrent 4.6.5"
    float progress = 0;
    double down_rate = 0, up_rate = 0;
    u64 downloaded = 0, uploaded = 0;
    bool incoming = false;
    bool utp = false;
    bool encrypted = false;
    bool seed = false;
    bool they_choke_us = true;
    bool we_interested = false;
    bool they_interested = false;
    bool we_choke_them = true;
    bool snubbed = false;
    bool optimistic = false;
    bool web_seed = false;
    std::string source;           // "Tracker", "DHT", "PEX", "LSD", "Incoming", "Web seed"
    std::string state;            // plain language: "Sending to you", "Busy (choking you)", ...
    int rtt_ms = -1;
    int requests_out = 0;
};

enum class TrackerState : u8 { not_contacted, updating, working, warning, error, disabled };

struct TrackerRow {
    std::string url;
    int tier = 0;
    TrackerState state = TrackerState::not_contacted;
    std::string message;
    int seeds = -1, leechers = -1, downloaded = -1;
    int peers_last = 0;
    i64 next_announce_in = -1;    // seconds
    bool auto_added = false;
    bool user_added = false;
};

struct FileRow {
    int index = 0;
    std::string path;
    u64 size = 0;
    float progress = 0;
    u8 priority = 4;              // 0 = skip, 1 low, 4 normal, 7 high
    bool media = false;
    bool streaming = false;       // being fetched for playback (Client::stream_file)
    float stream_buffer = 0;      // 0..1: how much of the start and end a player needs is here
};

enum class PieceState : u8 { missing = 0, unavailable, requested, partial, have };

struct SafetyNote {
    Severity severity = Severity::info;
    std::string title;
    std::string detail;
};

struct TorrentDetail {
    TorrentId id;
    std::string info_hash_v1;     // hex, empty if none
    std::string info_hash_v2;
    std::string magnet;
    std::string comment;
    std::string created_by;
    i64 creation_date = 0;
    u32 piece_length = 0;
    u32 num_pieces = 0;
    u32 pieces_have = 0;
    std::string save_path;
    std::vector<PeerRow> peers;
    std::vector<TrackerRow> trackers;
    std::vector<FileRow> files;
    // Piece map, downsampled to at most ~4096 cells: each cell is the dominant state.
    std::vector<PieceState> piece_map;
    std::vector<std::string> web_seeds;
    std::vector<float> down_history;  // last 300 s
    std::vector<float> up_history;
    std::vector<SafetyNote> safety;
    // Discovery sources (peers learned per source, this session).
    int from_tracker = 0, from_dht = 0, from_pex = 0, from_lsd = 0, from_incoming = 0;
    int connect_attempts = 0, connect_failures = 0;
    u64 wasted_bytes = 0;
    i64 active_seconds = 0;
    i64 seeding_seconds = 0;
};

enum class PortMapState : u8 { disabled, discovering, mapped, failed };

struct NetworkStatus {
    u16 listen_port = 0;
    bool listen_ok = false;
    std::string listen_error;
    Reachability reachability = Reachability::unknown;
    i64 last_incoming_ago = -1;     // seconds since the last incoming peer connection
    PortMapState port_map = PortMapState::disabled;
    std::string port_map_text;      // "Forwarded via UPnP on <router>" / error
    std::string external_ip;
    int dht_nodes = 0;
    int dht_nodes_v6 = 0;
    bool dht_reachable = false;     // receiving unsolicited DHT queries
    std::string bound_interface;    // empty = all
    bool vpn_ok = true;             // false when bound interface is down (kill switch engaged)
    bool online = true;
    bool proxy = false;
    std::string proxy_error;        // set while the proxy keeps failing
    int connections = 0;
    int connections_limit = 0;
};

struct DiskStatus {
    bool disk_bound = false;
    double write_ms_p95 = 0;
    double read_ms_p95 = 0;
    u64 cache_bytes = 0;
    u64 free_space = 0;           // download directory volume
    double hash_mb_s = 0;
    std::string sha_impl;         // "sha-ni", "armv8", "portable"
};

struct Notice {
    i64 unix_time = 0;
    Severity severity = Severity::info;
    std::string text;
    std::optional<TorrentId> torrent;
};

struct SessionSnapshot {
    u64 generation = 0;
    i64 unix_time = 0;
    double down_rate = 0, up_rate = 0;
    std::vector<float> down_history, up_history;   // last 300 s, oldest first
    u64 session_downloaded = 0, session_uploaded = 0;
    i64 down_limit = 0, up_limit = 0;              // effective global limits (0 = none)
    bool alt_speed = false;
    std::vector<TorrentRow> torrents;
    std::optional<TorrentDetail> focus;
    NetworkStatus net;
    DiskStatus disk;
    std::vector<Finding> global_findings;          // session-wide issues (firewalled, offline, ...)
    std::vector<Notice> notices;                   // recent events, newest last
    std::shared_ptr<const RssState> rss;           // feeds and rules (engine/rss_manager.hpp)
};

// Plain-language explanation of what a peer is doing, for the peers table.
std::string describe_peer_state(const PeerRow& p);

}  // namespace mn::engine
