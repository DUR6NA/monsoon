// Piece picker: decides which 16 KiB blocks to request from which peer, and keeps
// the per-piece / per-block download state the engine and the UI need.
//
// Order of preference in pick():
//   choked by the peer      -> only its allowed-fast pieces (BEP 6)
//   1. deadline pieces       (streaming; most urgent first, overrides everything)
//   2. partial pieces        this peer started / matching its speed class
//                            (sequential mode: everything in index order instead)
//   3. pieces the peer suggested (BEP 6)
//   4. new pieces            random until we have a few complete pieces, then
//                            rarest first within the highest priority, random
//                            tie-break so peers spread over different pieces
//   5. remaining partial pieces (other speed classes; "backup" blocks)
//   6. end-game              once every remaining block is requested: bounded
//                            duplicate requests for blocks outstanding elsewhere
// Outside end-game a block is never requested from two peers at once.
//
// pick() marks the blocks it returns as requested by that peer: call
// abort_request() for any you end up not sending.
//
// Availability counts only peers that sent a bitfield/have messages; peers that
// have everything (have_all, or a complete bitfield) are counted once in a seed
// counter, so they cost nothing per piece and don't affect rarest-first order.
//
// Performance: pieces that are wanted, missing and untouched live in buckets keyed
// by (priority, availability); every availability/priority update is O(1) and
// rarest-first visits only the buckets it needs. Peers whose pieces are scattered
// in the common buckets fall back to a scan of their own bitfield (bounded cost).
// No allocations on the pick path once warmed up.
//
// Single-threaded (network thread). PeerId values are opaque handles chosen by the
// engine; they must not be reused while the old peer still has requests or
// delivered blocks in unfinished pieces (use a 64-bit counter).
#pragma once

#include <span>
#include <utility>
#include <vector>

#include "base/bitfield.hpp"
#include "base/types.hpp"

namespace mn::wire {

using PeerId = u64;
inline constexpr PeerId no_peer = ~PeerId{0};

struct BlockRef {
    u32 piece = 0;
    u32 block = 0;  // index within the piece; byte offset = block * 16 KiB
    bool operator==(const BlockRef&) const = default;
};

enum class BlockState : u8 { none, requested, writing, finished };
enum class SpeedClass : u8 { slow, medium, fast };

struct PieceRange {
    u32 begin = 0;
    u32 end = 0;  // exclusive
};

struct PickOptions {
    SpeedClass speed = SpeedClass::medium;
    // Avoid joining pieces other peers started (fast peers / parole); new pieces
    // are taken whole when possible.
    bool prefer_whole_pieces = false;
    // Index order instead of rarest-first (priority 0 pieces are still skipped).
    bool sequential = false;
    // Time-critical pieces, most urgent range first (streaming). Picked before
    // anything else, in order.
    std::span<const PieceRange> deadlines;
    // Pieces the peer suggested (BEP 6 suggest_piece).
    std::span<const u32> suggested;
    // The peer chokes us: only pieces in allowed_fast may be requested.
    bool choked = false;
    std::span<const u32> allowed_fast;
    // Allow duplicate requests once every remaining block is requested.
    bool endgame = true;
    // Upper bound on simultaneous requests for one block in end-game (>= 2 to
    // enable duplicates).
    u32 endgame_max_requests = 2;
};

enum class ReceiveResult : u8 {
    accepted,   // block is now `writing`: send it to disk, then mark_written()
    duplicate,  // we already have this block (or the piece): drop the data
    invalid,    // out of range
};

// Per-piece state for the UI piece map.
enum class PieceStatus : u8 {
    have,
    hashing,      // all blocks written, waiting for the hash check
    partial,      // some blocks received
    requested,    // blocks requested, nothing received yet
    missing,      // wanted, available from some peer, not started
    unavailable,  // wanted, no connected peer has it
    skipped,      // priority 0 and not downloaded
};

struct UnavailableInfo {
    u32 pieces = 0;
    u64 bytes = 0;  // bytes still to download in those pieces
};

struct PickerStats {
    u32 num_pieces = 0;
    u32 have = 0;
    u32 wanted_total = 0;   // priority > 0 (including the ones we have)
    u32 wanted_left = 0;    // priority > 0 and missing
    u32 partial = 0;
    u32 hashing = 0;
    u32 seeds = 0;
    u64 wanted_bytes_left = 0;
    u32 unavailable_pieces = 0;
    u64 unavailable_bytes = 0;
    u32 min_wanted_availability = 0;  // over missing wanted pieces (0 if none left)
    double distributed_copies = 0;
    bool endgame = false;
};

class Picker {
public:
    Picker() = default;
    Picker(u64 total_size, u32 piece_length) { init(total_size, piece_length); }
    // (Re)initialise for a torrent; resets every piece to missing, priority 4.
    void init(u64 total_size, u32 piece_length);
    // Deterministic randomness (tests, benchmarks).
    void seed_random(u64 seed) { rng_ = seed; }
    // Pick randomly (not rarest-first) until we have this many pieces. Default 4.
    void set_random_first_pieces(u32 n) { random_first_ = n; }

    // ---- geometry -------------------------------------------------------------
    u32 num_pieces() const { return n_; }
    u32 piece_length() const { return piece_len_; }
    u32 piece_size(u32 piece) const;     // bytes to download (excludes padding)
    u32 blocks_in_piece(u32 piece) const;
    u32 block_length(BlockRef b) const;  // bytes in that block
    u32 max_blocks_per_piece() const { return bpp_; }
    // BEP 47 pad files: the last `pad_bytes` of `piece` are padding and are never
    // requested (the engine supplies the zeros). Call before downloading the
    // piece; in-progress state for it is discarded.
    void set_pad_bytes(u32 piece, u32 pad_bytes);

    // ---- our pieces -----------------------------------------------------------
    // Resume data / recheck: mark a piece as had or not had (drops partial state).
    void set_have(u32 piece, bool have = true);
    bool have(u32 piece) const { return piece < n_ && (flags_[piece] & kHave); }
    const Bitfield& have_bitfield() const { return have_; }
    u32 num_have() const { return have_count_; }
    bool is_seed() const { return n_ > 0 && have_count_ == n_; }

    // ---- priorities (0 = skip, 1..7; default 4) -------------------------------
    void set_priority(u32 piece, u8 prio);
    void set_priorities(std::span<const u8> prios);  // one per piece; bulk, O(n)
    u8 priority(u32 piece) const { return piece < n_ ? prio_[piece] : u8{0}; }

    // ---- availability -----------------------------------------------------------
    void inc_availability(u32 piece);                // have message
    void dec_availability(u32 piece);                // lt_donthave
    void inc_availability(const Bitfield& has);      // bitfield message
    void dec_availability(const Bitfield& has);      // disconnect of a bitfield peer
    void add_seed();                                 // have_all / complete bitfield
    void remove_seed();                              // disconnect of such a peer
    // A bitfield peer completed through have messages: move it to the seed counter.
    void peer_became_seed(const Bitfield& has);
    u32 availability(u32 piece) const { return piece < n_ ? avail_[piece] + num_seeds_ : 0; }
    u32 num_seeds() const { return num_seeds_; }

    // ---- picking ------------------------------------------------------------------
    // Appends up to `num_blocks` blocks to `out` and marks them requested by
    // `peer`. `peer_has` = the peer's pieces, or nullptr for a seed. Returns the
    // number of blocks added.
    size_t pick(PeerId peer, const Bitfield* peer_has, u32 num_blocks, const PickOptions& opts,
                std::vector<BlockRef>& out);
    // Does the peer have a piece we want and don't have? (nullptr = seed)
    bool is_interesting(const Bitfield* peer_has) const;
    bool is_interesting(u32 piece) const { return piece < n_ && want_.get(piece); }
    // Every remaining wanted block that some peer can provide is requested.
    bool in_endgame() const;

    // ---- block bookkeeping ----------------------------------------------------------
    // Record a request made outside pick(). A second request for an already
    // requested block (end-game) is allowed. Returns false if invalid, already
    // requested by this peer, or already received.
    bool mark_requested(BlockRef b, PeerId peer);
    // The request was cancelled, rejected, timed out or the peer choked us /
    // disconnected.
    void abort_request(BlockRef b, PeerId peer);
    // Abort every outstanding request of `peer` (disconnect).
    void abort_peer(PeerId peer);
    // Block data arrived from `peer` (requested or not).
    ReceiveResult mark_received(BlockRef b, PeerId peer);
    // The block is on disk. Returns true when that completed the piece (it is now
    // `hashing`; report the result with piece_passed / piece_failed).
    bool mark_written(BlockRef b);
    // Disk write failed: the block goes back to `none`.
    void mark_write_failed(BlockRef b);
    void piece_passed(u32 piece);
    // Hash check failed: every block is reset. The distinct peers that delivered
    // blocks of the piece are appended to `contributors` (if given) so the engine
    // can track and ban repeat offenders.
    void piece_failed(u32 piece, std::vector<PeerId>* contributors = nullptr);

    BlockState block_state(BlockRef b) const;
    u32 block_requests(BlockRef b) const;  // outstanding requests for the block
    PeerId block_peer(BlockRef b) const;   // requester (requested) or deliverer (writing/finished)
    bool is_partial(u32 piece) const { return piece < n_ && (flags_[piece] & kPartial); }
    bool is_hashing(u32 piece) const;

    // ---- diagnostics ------------------------------------------------------------------
    u32 num_wanted_total() const { return wanted_total_; }
    u32 num_wanted_left() const { return wanted_total_ - wanted_have_; }
    u64 wanted_bytes_left() const { return wanted_bytes_left_; }
    u32 num_partial() const { return static_cast<u32>(partials_.size()); }
    // Wanted, missing pieces no connected peer has: the download can't finish until
    // a peer with them shows up. O(number of such pieces + partial pieces).
    UnavailableInfo unavailable() const;
    // libtorrent-style distributed copies: the lowest availability (counting
    // ourselves) plus the fraction of pieces above it. O(n).
    double distributed_copies() const;
    PieceStatus piece_status(u32 piece) const;
    void piece_map(std::vector<PieceStatus>& out) const;  // O(n)
    PickerStats stats() const;                              // O(n)

private:
    static constexpr u8 kHave = 1, kQueued = 2, kPartial = 4;
    static constexpr u32 kBands = 7;  // priorities 7..1

    struct Partial {
        u32 piece;
        u32 slot;  // block arena slot
        u32 blocks;
        u32 requested = 0, writing = 0, finished = 0;
        u32 first_free = 0;  // no `none` block below this index
        PeerId owner = no_peer;
        SpeedClass speed = SpeedClass::medium;
        u32 free() const { return blocks - requested - writing - finished; }
    };
    struct ExtraRequest {  // end-game duplicate requesters
        u32 piece;
        u32 block;
        PeerId peer;
    };
    struct Ctx;  // per-pick state
    struct Cand {
        u64 key;
        u32 piece;
    };

    // queue (untouched wanted pieces)
    u32 bucket_of(u32 p) const { return (kBands - prio_[p]) * stride_ + avail_[p]; }
    void queue_add(u32 p);
    void queue_remove(u32 p);
    void rebuild_queue(u32 stride);
    void ensure_queue();  // rebuild the buckets after bulk availability changes
    void requeue_if_wanted(u32 p);
    bool any_queued_available() const;
    u32 queued_min_availability() const;  // non-seed availability; UINT32_MAX if none
    // partials
    Partial& make_partial(u32 p, PeerId owner, SpeedClass speed);
    void remove_partial(u32 p);
    Partial* partial_of(u32 p) { return (flags_[p] & kPartial) ? &partials_[idx_[p]] : nullptr; }
    const Partial* partial_of(u32 p) const { return (flags_[p] & kPartial) ? &partials_[idx_[p]] : nullptr; }
    size_t slot_index(const Partial& pt, u32 block) const { return size_t{pt.slot} * bpp_ + block; }
    void set_block_state(Partial& pt, u32 block, BlockState s);
    void release_if_empty(u32 p);
    bool extra_remove(u32 piece, u32 block, PeerId peer);
    bool extra_has(u32 piece, u32 block, PeerId peer) const;
    void extra_purge(u32 piece);
    bool valid(BlockRef b) const { return b.piece < n_ && b.block < blocks_in_piece(b.piece); }
    void change_have(u32 p, bool have);
    // picking
    void take_free(Ctx& c, Partial& pt);
    void take_new(Ctx& c, u32 p);
    void take_any(Ctx& c, u32 p);
    void pick_partials(Ctx& c, bool preferred);
    void pick_new(Ctx& c);
    void pick_sparse(Ctx& c, bool random_order);
    void pick_sequential(Ctx& c);
    void pick_busy(Ctx& c);
    u64 rand64();
    u32 rand_below(u32 n) { return static_cast<u32>((u64{static_cast<u32>(rand64() >> 32)} * n) >> 32); }

    // geometry
    u32 n_ = 0;
    u32 piece_len_ = 0;
    u32 last_len_ = 0;
    u32 bpp_ = 0;
    std::vector<std::pair<u32, u32>> pads_;  // (piece, pad bytes), sorted
    // per piece
    std::vector<u32> avail_;
    std::vector<u8> prio_;
    std::vector<u8> flags_;
    std::vector<u32> idx_;  // position in its bucket (queued) or index in partials_ (partial)
    Bitfield have_;
    Bitfield want_;  // priority > 0 and not had
    // queue
    u32 stride_ = 0;  // availability levels per priority band
    std::vector<std::vector<u32>> buckets_;
    u32 queued_ = 0;
    // Bucket positions are stale (bulk bitfield update); flags/queued_ stay exact.
    bool dirty_ = false;
    // partial pieces and their blocks
    std::vector<Partial> partials_;
    std::vector<u32> free_slots_;
    u32 num_slots_ = 0;
    std::vector<u8> bstate_;
    std::vector<u8> breq_;
    std::vector<PeerId> bpeer_;
    std::vector<ExtraRequest> extra_;
    // counters
    u32 have_count_ = 0;
    u32 wanted_total_ = 0;
    u32 wanted_have_ = 0;
    u64 wanted_bytes_left_ = 0;
    u32 num_seeds_ = 0;
    u32 seq_cursor_ = 0;
    u32 random_first_ = 4;
    u64 rng_ = 0x9E3779B97F4A7C15ull;
    // scratch (reused across picks)
    std::vector<Cand> cands_;
    std::vector<u32> chosen_;
};

}  // namespace mn::wire
