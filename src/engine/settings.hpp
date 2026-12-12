// User settings, persisted as human-readable JSON (settings.json).
#pragma once

#include <string>
#include <vector>

#include "base/json.hpp"
#include "base/types.hpp"

namespace mn::engine {

enum class EncryptionPolicy : u8 { disabled, prefer, require };
enum class SeedGoalAction : u8 { pause, remove, remove_with_files };
enum class ProxyType : u8 { none, socks5, http };

struct ProxySettings {
    ProxyType type = ProxyType::none;
    std::string host;
    u16 port = 1080;
    std::string user;
    std::string password;
    bool peers = true;      // route peer connections through the proxy
    bool trackers = true;   // route tracker/web seed HTTP through the proxy
};

struct Settings {
    // Downloads
    std::string download_dir;           // default: the OS downloads folder
    bool use_incomplete_dir = false;
    std::string incomplete_dir;         // move to download_dir when complete
    bool start_paused = false;
    bool preallocate = false;
    bool keep_awake = true;             // don't let the computer sleep while downloading
    bool create_subfolder = true;
    bool confirm_delete = true;
    bool safety_scan = true;            // warn about executables in media torrents etc.

    // Speed (bytes/s, 0 = unlimited)
    i64 down_limit = 0;
    i64 up_limit = 0;
    i64 alt_down_limit = 1024 * 1024;
    i64 alt_up_limit = 256 * 1024;
    bool alt_speed = false;
    bool alt_schedule = false;
    int alt_from_minute = 9 * 60;       // minutes after midnight, local time
    int alt_to_minute = 17 * 60;
    u8 alt_days = 0x1F;                 // bit 0 = Monday ... bit 6 = Sunday
    bool smart_bandwidth = true;        // back off when the connection gets congested (LEDBAT / latency aware)

    // Queue
    int max_active_downloads = 5;
    int max_active_seeds = 10;
    int max_active_total = 20;
    bool skip_slow_in_queue = true;     // stalled torrents don't take a download slot

    // Seeding goals (0 = none)
    double ratio_limit = 0;
    i64 seed_minutes_limit = 0;
    SeedGoalAction seed_goal_action = SeedGoalAction::pause;

    // Connection
    u16 listen_port = 0;                // 0 = choose a random port once and remember it
    bool port_mapping = true;           // UPnP / NAT-PMP / PCP
    int max_connections = 600;
    int max_connections_per_torrent = 120;
    int max_uploads_per_torrent = 8;
    bool enable_tcp = true;
    bool enable_utp = true;
    EncryptionPolicy encryption = EncryptionPolicy::prefer;
    bool enable_dht = true;
    bool enable_pex = true;
    bool enable_lsd = true;
    bool anonymous_mode = false;        // hide client identity, no external IP to trackers
    std::string bind_interface;         // empty = all interfaces
    bool kill_switch = true;            // stop traffic if the bound interface disappears
    ProxySettings proxy;
    bool ip_filter = false;
    std::string ip_filter_path;

    // Automation ("Swarm Boost")
    bool auto_trackers = true;          // add proven public trackers to starving public torrents
    bool fetch_tracker_lists = true;    // refresh the public tracker list daily
    std::string tracker_list_url = "https://newtrackon.com/api/stable";
    bool smart_queue = true;            // rotate stalled torrents out of active slots
    bool auto_retry = true;             // "Auto resume": resume on launch, after network/VPN/sleep recovery,
                                        // and retry transient errors with backoff
    bool peer_turnover = true;          // replace idle peers with fresh ones when slow
    bool watch_folder_enabled = false;
    std::string watch_folder;
    bool agent_access = true;           // AI agents may manage torrents over MCP (`monsoon mcp`, same user only)

    // Interface
    std::string theme = "system";       // "system", "dark", "light"
    std::string accent = "teal";
    bool notifications = true;
    bool close_to_tray = true;          // closing the window keeps Monsoon running in the tray
    bool tray_hint_shown = false;       // "still running in the tray" was shown once
    float ui_scale = 1.0f;
};

Json settings_to_json(const Settings& s);
Settings settings_from_json(const Json& j);  // missing keys keep their defaults
// Clamp out-of-range values (negative limits, zero connection caps, ...).
void sanitize(Settings& s);

}  // namespace mn::engine
