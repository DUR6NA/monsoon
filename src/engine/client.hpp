// The interface the UI talks to. Implemented by the real engine Session and by
// the app's DemoSession. All methods are thread-safe and non-blocking unless
// noted; results show up in the next snapshot.
#pragma once

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "base/error.hpp"
#include "engine/model.hpp"
#include "engine/rss_manager.hpp"
#include "engine/settings.hpp"

namespace mn::engine {

struct AddRequest {
    std::string source;          // magnet link, info-hash, http(s) URL or local .torrent path
    Bytes torrent_bytes;         // contents of a .torrent (takes precedence over `source`)
    std::string save_path;       // empty = default download folder
    bool paused = false;
    bool sequential = false;
    std::string category;
    std::vector<u8> file_priorities;  // empty = all normal
    // Added without anyone looking (RSS rule, watch folder): paused if the
    // safety scan flags its contents.
    bool unattended = false;
    // Optional: when `source` is an http(s) link, called on the network thread
    // once the .torrent has been fetched and added (or that failed).
    std::function<void(Error)> on_fetched;
};

struct AddPreview {
    bool ok = false;
    std::string error;
    bool is_magnet = false;
    bool has_metadata = false;
    bool duplicate = false;       // already in the list
    bool is_private = false;
    std::string name;
    u64 size = 0;
    std::vector<FileRow> files;
    std::vector<SafetyNote> safety;
    std::vector<std::string> trackers;
    std::string info_hash;        // hex (v1, or v2 for v2-only)
    std::string comment;
    std::string created_by;
    u64 free_space = 0;           // on the default save volume
};

class Client {
public:
    virtual ~Client() = default;

    virtual std::shared_ptr<const SessionSnapshot> snapshot() const = 0;
    // Called (from any thread) whenever a new snapshot is published.
    virtual void set_snapshot_listener(std::function<void()> fn) = 0;
    // Which torrent's details (peers, files, trackers, pieces) to include.
    virtual void set_focus(std::optional<TorrentId> id) = 0;

    // Parses a magnet / .torrent and runs the safety scan, without adding it.
    virtual AddPreview preview(const AddRequest& req) = 0;
    virtual Error add(const AddRequest& req) = 0;
    virtual void remove(const TorrentId& id, bool delete_files) = 0;
    virtual void pause(const TorrentId& id) = 0;
    virtual void resume(const TorrentId& id) = 0;
    virtual void force_start(const TorrentId& id) = 0;
    virtual void recheck(const TorrentId& id) = 0;
    virtual void reannounce(const TorrentId& id) = 0;
    virtual void pause_all() = 0;
    virtual void resume_all() = 0;
    virtual void queue_move(const TorrentId& id, int delta) = 0;  // -1 up, +1 down, INT_MIN top, INT_MAX bottom
    virtual void set_file_priorities(const TorrentId& id, std::vector<u8> priorities) = 0;
    virtual void set_sequential(const TorrentId& id, bool on) = 0;
    // "Play while downloading": fetch this file's start and end first, then the
    // rest in order, and start the torrent now. FileRow::stream_ready says when
    // enough is there to open it in a player.
    virtual void stream_file(const TorrentId& id, int file_index) = 0;
    virtual void set_limits(const TorrentId& id, i64 down, i64 up) = 0;
    virtual void move_storage(const TorrentId& id, std::string path) = 0;
    virtual void add_trackers(const TorrentId& id, std::vector<std::string> urls) = 0;
    virtual void set_category(const TorrentId& id, std::string category) = 0;
    // Applies a Swarm Doctor fix to one torrent (or session-wide when id is empty).
    virtual void apply_fix(std::optional<TorrentId> id, FixKind fix) = 0;

    // RSS feeds and auto-download rules; their state is SessionSnapshot::rss.
    virtual Error rss_add_feed(const std::string&) { return Error(Errc::unsupported, "RSS isn't available here"); }
    virtual void rss_remove_feed(const std::string&) {}
    virtual void rss_refresh(const std::string&) {}  // empty = every feed
    virtual void rss_set_feed_enabled(const std::string&, bool) {}
    // Adds a rule, or replaces the one called `old_name`.
    virtual Error rss_set_rule(const RssRule&, const std::string& /*old_name*/) { return Error(Errc::unsupported, "RSS isn't available here"); }
    virtual void rss_remove_rule(const std::string&) {}
    virtual Error rss_download(const std::string& /*feed_url*/, const std::string& /*item_key*/) { return Error(Errc::unsupported, "RSS isn't available here"); }
    // Applies a rule to what's already in the feeds; returns how many torrents it added.
    virtual int rss_download_matching(const std::string&) { return 0; }

    virtual Settings settings() const = 0;
    virtual void apply_settings(const Settings& s) = 0;
    virtual void set_alt_speed(bool on) = 0;

    // Complete .torrent bytes for export (empty while metadata is missing).
    virtual std::string export_torrent(const TorrentId& id) = 0;
    // Absolute path of a file inside a torrent (for "Play" / "Show in folder").
    virtual std::string file_path(const TorrentId& id, int file_index) = 0;
};

}  // namespace mn::engine
