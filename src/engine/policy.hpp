// Pure decision logic used by the session: queueing, choking and the
// auto-manager. Kept free of I/O so it can be tested exhaustively.
#pragma once

#include <vector>

#include "base/types.hpp"

namespace mn::engine::policy {

// ---------------------------------------------------------------------------
// Queue: which torrents get to run.
// ---------------------------------------------------------------------------
struct QueueEntry {
    u32 key = 0;               // caller's handle
    int position = 0;          // user-visible queue order (lower runs first)
    bool wants_download = true;   // incomplete
    bool user_paused = false;
    bool force_started = false;   // ignores limits
    bool stalled = false;      // no payload for a while and nothing to fetch (smart queue)
    bool errored = false;
    bool checking = false;     // checking counts as an active download slot
};
struct QueueLimits {
    int max_downloads = 5;     // -1 = unlimited
    int max_seeds = 10;
    int max_total = 20;
    bool skip_stalled = true;  // stalled downloads don't consume a slot
};
// Returns, for each entry (same order), whether it should be active.
std::vector<bool> decide_queue(const std::vector<QueueEntry>& entries, const QueueLimits& limits);

// ---------------------------------------------------------------------------
// Choker: which peers we upload to.
// ---------------------------------------------------------------------------
struct ChokeCandidate {
    u32 key = 0;
    bool interested = false;     // they want our data
    bool unchoked = false;       // currently unchoked by us
    double rate_from_them = 0;   // payload bytes/s they send us (reciprocation)
    double rate_to_them = 0;     // payload bytes/s we send them
    i64 seconds_connected = 0;
    i64 seconds_since_unchoke = 0;  // how long the current unchoke has lasted
    float their_progress = 0;
    bool is_seed = false;        // seeds never need our data
};
struct ChokeOptions {
    int slots = 8;               // regular upload slots (optimistic slot is extra)
    bool seeding = false;        // we're a seed: choose by upload efficiency, rotate fairly
    bool rotate_optimistic = false;  // pick a new optimistic peer this round (every 30 s)
    u32 current_optimistic = 0;  // 0 = none
    u64 random_seed = 0;
};
struct ChokeResult {
    std::vector<u32> unchoke;    // all peers to have unchoked after this round
    u32 optimistic = 0;
};
ChokeResult decide_unchokes(const std::vector<ChokeCandidate>& peers, const ChokeOptions& opts);

// Automatic upload slots: grow while each slot is well used and the upload
// limit isn't reached; shrink when slots are starved.
int auto_upload_slots(int current, double up_rate, i64 up_limit, int peers_interested);

// ---------------------------------------------------------------------------
// Auto-manager ("Swarm Boost") decisions per torrent.
// ---------------------------------------------------------------------------
struct BoostFacts {
    bool is_private = false;
    bool downloading = false;
    bool has_metadata = true;
    i64 seconds_active = 0;
    int peers_known = 0;
    int peers_connected = 0;
    int connect_candidates = 0;
    int trackers_total = 0;
    int trackers_working = 0;
    double down_rate = 0;
    bool seeds_missing = false;          // unavailable pieces and no seeds connected
    i64 seconds_since_boost = -1;        // -1 never boosted
    i64 seconds_since_reannounce = 1 << 30;
    i64 seconds_since_dht_lookup = 1 << 30;
    int boost_rounds = 0;                // how many times trackers were added already
};
struct BoostActions {
    bool add_trackers = false;
    int tracker_count = 0;               // how many to add from the pool
    bool reannounce = false;
    bool dht_lookup = false;
    bool raise_connection_limit = false;
};
BoostActions decide_boost(const BoostFacts& f, bool auto_trackers_enabled);

}  // namespace mn::engine::policy
