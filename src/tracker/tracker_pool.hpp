// TrackerPool: session-wide tracker reputation and the source of extra public
// trackers for starving torrents.
//
// The pool learns, per normalised announce URL and across all torrents, how
// often a tracker answers, how fast, and how many peers it returns. It ranks
// candidates for auto-adding to PUBLIC torrents that cannot find peers. It
// ships a curated list of long-lived public trackers, merges plain-text lists
// (one URL per line, as served by newtrackon.com/api/stable or the ngosang
// trackerslist) and persists itself as bencode.
//
// Private torrents must never report to the pool (their URLs carry passkeys);
// TrackerManager enforces that. Learned URLs are only suggested for other
// torrents when they look secret-free (see looks_public_tracker_url).
//
// Not thread-safe: use it from the network thread.
#pragma once

#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "base/bencode.hpp"
#include "base/error.hpp"
#include "base/types.hpp"

namespace mn::tracker {

enum class PoolOrigin : u8 {
    builtin = 0,  // shipped with Monsoon
    list = 1,     // merged from a downloaded tracker list
    learned = 2,  // seen in a public torrent
    user = 3,     // added by the user to the global list
};
const char* pool_origin_name(PoolOrigin o);

struct TrackerReputation {
    std::string url;  // normalised
    PoolOrigin origin = PoolOrigin::learned;
    u32 attempts = 0;
    u32 successes = 0;
    u32 consecutive_failures = 0;
    double mean_response_ms = 0;  // moving average over successful announces
    double mean_peers = 0;        // moving average of peers returned per successful announce
    i64 last_success = 0;         // unix seconds, 0 = never
    i64 last_failure = 0;
    i64 added = 0;
};

class TrackerPool {
public:
    struct MergeResult {
        size_t added = 0;
        size_t duplicates = 0;
        size_t invalid = 0;
    };

    // `with_builtin`: seed the pool with builtin_trackers().
    explicit TrackerPool(bool with_builtin = true, i64 now_unix = 0);

    // Curated long-lived public trackers (UDP and HTTPS).
    static std::span<const std::string_view> builtin_trackers();

    // --- learning -----------------------------------------------------------
    // Unknown URLs are added with origin `learned`.
    void record_success(std::string_view url, Millis response_time, size_t peers, i64 now_unix);
    void record_failure(std::string_view url, i64 now_unix);

    // --- list management ------------------------------------------------------
    // Adds a URL (or upgrades the origin of an existing one: user > list >
    // builtin > learned). False when the URL is invalid or unsupported.
    bool add(std::string_view url, PoolOrigin origin, i64 now_unix);
    // Removes the URL and blocks it from being re-added by learning, list
    // merges or the built-in list (an explicit add(..., user) unblocks it).
    bool remove(std::string_view url);
    bool blocked(std::string_view url) const;
    // Merges a plain-text list: one URL per line; blank lines, comments (#)
    // and surrounding whitespace ignored; separators "," ";" and spaces also
    // accepted. Only http/https/udp URLs are taken.
    MergeResult merge_list(std::string_view text, i64 now_unix, PoolOrigin origin = PoolOrigin::list);

    // --- ranking ----------------------------------------------------------------
    // Best `max` trackers to add to a public torrent, excluding `exclude`
    // (URLs in any form; they are normalised). At most one URL per host.
    // Trackers that look dead (many consecutive failures, no recent success)
    // and learned URLs that may carry secrets are never suggested.
    std::vector<std::string> candidates(size_t max, std::span<const std::string> exclude, i64 now_unix) const;
    // Higher is better, roughly in [0, 1].
    double score(const TrackerReputation& r, i64 now_unix) const;
    bool suggestible(const TrackerReputation& r, i64 now_unix) const;

    // --- inspection ---------------------------------------------------------------
    const TrackerReputation* find(std::string_view url) const;
    std::vector<TrackerReputation> entries() const;  // sorted by URL
    size_t size() const { return entries_.size(); }

    // Cap on stored entries; the worst-scoring learned entries are evicted first.
    void set_max_entries(size_t n);

    // --- persistence ----------------------------------------------------------------
    BValue to_bencode() const;
    // Replaces the learned statistics with the saved ones (built-in entries
    // missing from the file are kept). Invalid entries are skipped.
    Error from_bencode(const BValue& v);
    std::string save() const { return bencode(to_bencode()); }
    Error load(ByteSpan data);

private:
    TrackerReputation* lookup_or_add(std::string_view url, i64 now_unix);
    void enforce_cap(i64 now_unix, size_t limit);

    std::unordered_map<std::string, TrackerReputation> entries_;
    std::unordered_set<std::string> blocked_;
    size_t max_entries_ = 4000;
};

}  // namespace mn::tracker
