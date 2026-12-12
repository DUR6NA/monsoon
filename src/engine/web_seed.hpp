// Web seeds (BEP 19, "GetRight style"): downloading pieces over HTTP(S) from
// the mirrors listed in a torrent's "url-list" (or a magnet's ws=).
//
// One WebSeed per URL per torrent, owned by the Torrent while its networking
// runs (created when networking starts and metadata is known, destroyed on
// pause, stop and removal). It behaves like a peer that has every piece:
//
// * Picking goes through wire::Picker under the seed's own PeerId, so a block
//   is never requested from a peer and the web seed at once (outside
//   end-game). A request is a contiguous run of blocks: whole pieces, extended
//   over consecutive untouched wanted pieces up to a few MB, in the picker's
//   order (deadline / sequential / rarest-first).
// * A run maps onto file byte ranges; each non-pad range is one HTTP request
//   with `Range: bytes=a-b`, streamed and validated (206 + Content-Range, or a
//   200 for a whole file) before any byte is used. BEP 47 pad files are
//   zero-filled locally and never requested. Bodies are capped to the bytes
//   requested.
// * Data goes through Torrent's block path (picker, disk write, hashing,
//   stats) and is charged to Torrent::download_path() rate-limit channels.
// * HTTP runs on Session::web_seed_http(): its own workers (downloads never
//   delay tracker announces), proxied when settings.proxy.trackers is on.
// * Failures (HTTP errors, redirect loops, short bodies, stalls, timeouts,
//   data that fails the hash check) back off exponentially, honouring
//   Retry-After on 503. A 404/410/416 for one file blocks just that file for
//   hours. A web seed that delivered corrupt data is never banned by IP; it
//   backs off and avoids the failed pieces.
//
// Network thread only. Never invokes callbacks after destruction.
#pragma once

#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "base/error.hpp"
#include "base/types.hpp"
#include "engine/model.hpp"
#include "engine/stats.hpp"
#include "wire/picker.hpp"

namespace mn::storage {
class FileLayout;
}

namespace mn::engine {

class Session;
class Torrent;
class TorrentInfo;

// ---------------------------------------------------------------------------
// Pure helpers (unit-tested)
// ---------------------------------------------------------------------------

// The original (unsanitized) names BEP 19 URLs are built from. Paths stored in
// TorrentInfo are sanitized for the local file system, so they are recovered
// from the raw info dictionary; when that fails the sanitized ones are used.
struct WebSeedNames {
    bool multi_file = false;
    std::string name;  // the torrent's name (name.utf-8, else name)
    // Per TorrentInfo::files() entry: the path components below the torrent
    // name (multi-file only; empty for pad files and single-file torrents).
    std::vector<std::vector<std::string>> paths;
};
WebSeedNames web_seed_names(const TorrentInfo& info);

// URL of one file (BEP 19). Single-file: `base` as is, or base + escaped name
// when it ends with '/'. Multi-file: base ('/' added if missing) + name + '/'
// + each path component, each URL-escaped. A query string in `base` is kept
// after the path; a fragment is dropped.
std::string web_seed_file_url(std::string_view base, const WebSeedNames& names, size_t file);

// A contiguous range of the torrent's byte stream split at file boundaries.
struct WebSeedSegment {
    u32 file = 0;            // index into FileLayout::files()
    u64 file_offset = 0;     // first byte inside that file
    u64 length = 0;
    u64 buffer_offset = 0;   // offset from the start of the range
    bool pad = false;        // BEP 47 padding: zeros, never requested
    bool operator==(const WebSeedSegment&) const = default;
};
// Empty files are skipped. The range must lie inside the torrent.
std::vector<WebSeedSegment> web_seed_segments(const storage::FileLayout& layout, u64 offset, u64 length);

// "bytes=<offset>-<offset + length - 1>" (length > 0).
std::string web_seed_range(u64 offset, u64 length);

// Checks the head of a 2xx response to a request for `length` bytes at
// `offset` of a `file_size`-byte file. Returns an empty string when the body
// will be exactly those bytes, else what's wrong.
std::string check_web_seed_response(int status, const std::vector<std::pair<std::string, std::string>>& headers,
                                    u64 offset, u64 length, u64 file_size);

// Retry-After as delta-seconds (HTTP-dates and junk give nullopt), clamped to
// a day.
std::optional<Seconds> parse_retry_after(std::string_view value);

// Removes duplicates and empty entries, keeping the first occurrence.
void dedupe_web_seeds(std::vector<std::string>& urls);

// ---------------------------------------------------------------------------
// One web seed of one torrent
// ---------------------------------------------------------------------------
class WebSeed {
public:
    WebSeed(Session& session, Torrent& torrent, std::string url);
    ~WebSeed();
    WebSeed(const WebSeed&) = delete;
    WebSeed& operator=(const WebSeed&) = delete;

    // Once a second: meters, stall detection, retries, new requests.
    void tick(TimePoint now);
    // Starts requests if there is room (cheap when there's nothing to do).
    void fill();
    // `piece`, which this seed delivered data for, failed its hash check
    // (`sole_source`: nobody else contributed to it).
    void on_hash_failed(u32 piece, bool sole_source);

    wire::PeerId key() const { return key_; }
    const std::string& url() const { return url_; }
    // Not serving right now: the last attempt failed (and nothing succeeded
    // since), or every file still needed is missing on the server.
    bool failing() const;
    bool downloading() const { return !runs_.empty(); }
    double down_rate() const { return down_.smooth(); }
    u64 downloaded() const { return down_.total(); }
    std::string status(TimePoint now) const;
    PeerRow row(TimePoint now) const;

private:
    struct Run;

    bool can_request(TimePoint now) const;
    u64 target_bytes() const;
    bool start_run(TimePoint now);
    bool range_blocked(u64 offset, u64 length, TimePoint now) const;
    bool block_usable(wire::BlockRef b, TimePoint now) const;
    u64 block_offset(wire::BlockRef b) const;
    void issue(Run& run);
    bool on_head(u64 run_id, int status, const std::vector<std::pair<std::string, std::string>>& headers);
    bool on_chunk(u64 run_id, ByteSpan data);
    void on_response(u64 run_id, int status, const std::string& retry_after, Error error);
    void deliver(Run& run);
    void drop_run(u64 run_id);
    Run* find_run(u64 run_id);
    void fail(std::string why, TimePoint now, std::optional<Seconds> retry_after = std::nullopt, Duration min_wait = {});
    void succeeded();
    void set_seed_counted(bool on);
    std::string file_url(u32 file);

    Session& session_;
    Torrent& torrent_;
    std::string url_;
    std::string host_;
    bool https_ = false;
    wire::PeerId key_;
    std::shared_ptr<bool> alive_;
    std::shared_ptr<storage::FileLayout> layout_;
    WebSeedNames names_;
    std::unordered_map<u32, std::string> url_cache_;

    std::vector<std::unique_ptr<Run>> runs_;
    u64 next_run_ = 0;
    std::vector<wire::BlockRef> picked_;  // scratch

    // Health
    int failures_ = 0;           // consecutive failed attempts
    int hash_failures_ = 0;
    TimePoint retry_at_{};
    std::string last_error_;
    std::unordered_map<u32, TimePoint> file_blocked_until_;  // 404/410/416 per file
    std::unordered_map<u32, TimePoint> bad_pieces_;          // sent corrupt by this seed alone
    bool nothing_to_get_ = false;  // last pick found only blocked files / bad pieces
    bool seed_counted_ = false;    // counted in the picker's availability
    bool waiting_quota_ = false;

    RateMeter down_{5};
};

}  // namespace mn::engine
