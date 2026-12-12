// Fetching BEP 52 piece layers from peers.
//
// A v2 (or hybrid) torrent added from a magnet link only gets the info
// dictionary through ut_metadata. Its "piece layers" (one SHA-256 per piece
// for every file larger than a piece) live outside the info dictionary and
// have to be requested from peers with "hash request" messages.
//
// PieceLayerFetcher is the network-thread state machine for that: it splits
// each missing layer into chunks of 512 hashes, hands chunks to peers that can
// serve them (spreading them out, at most a few per peer), times out and
// re-assigns slow ones, remembers which peers rejected what, and verifies
// every response against the file's pieces root with the uncle hashes before
// storing a single hash. It does no I/O; the torrent sends the requests it
// picks and feeds back what arrives.
#pragma once

#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

#include "base/bitfield.hpp"
#include "base/hash.hpp"
#include "base/types.hpp"
#include "wire/messages.hpp"

namespace mn::engine {

class PieceLayerFetcher {
public:
    struct File {
        size_t file_index = 0;  // index in TorrentInfo::files()
        Hash32 pieces_root;
        u64 size = 0;
        u32 first_piece = 0;    // global index of the file's first piece
    };
    struct Config {
        Duration timeout = std::chrono::seconds(30);       // a request gets re-assigned after this
        Duration refuse_backoff = std::chrono::seconds(60);  // don't ask a refusing peer for the same chunk sooner
        size_t max_per_peer = 2;                             // outstanding requests per peer
    };

    // `files` = the files whose layer is missing (each larger than one piece).
    PieceLayerFetcher(u32 piece_length, std::vector<File> files, Config cfg);
    PieceLayerFetcher(u32 piece_length, std::vector<File> files) : PieceLayerFetcher(piece_length, std::move(files), Config{}) {}

    bool done() const { return files_done_ == files_.size(); }

    // Next request for `peer`, or nullopt. `peer_has` = the peer's pieces, or
    // nullptr for a seed. Unless `relaxed`, only chunks covering at least one
    // piece the peer has are handed out (a peer that has data from a file
    // normally has its hashes). The request is recorded as outstanding.
    std::optional<wire::HashRequest> pick(u64 peer, const Bitfield* peer_has, TimePoint now, bool relaxed = false);

    enum class Outcome : u8 {
        accepted,       // verified and stored
        file_complete,  // ...and that completed a file's layer (see file_index)
        unexpected,     // not a request outstanding with this peer (late, duplicate, unsolicited): ignored
        invalid,        // matched a request but failed verification: the peer sent bad data
    };
    struct Result {
        Outcome outcome = Outcome::unexpected;
        std::vector<size_t> completed;  // file_complete: the files whose layer is now known
        std::string why;                // invalid: what was wrong
    };
    Result on_hashes(u64 peer, const wire::HashRequest& hdr, ByteSpan payload, TimePoint now);
    // "hash reject": the chunk goes back to the pool; this peer isn't asked
    // for it again until refuse_backoff passes.
    void on_reject(u64 peer, const wire::HashRequest& hdr, TimePoint now);
    // The peer disconnected: its chunks go back to the pool.
    void on_peer_gone(u64 peer);
    // Outstanding requests older than the timeout go back to the pool (the
    // peer counts as refusing them). Returns the peers that timed out.
    std::vector<u64> expire(TimePoint now);
    // Forget all refusals (user asked to retry).
    void clear_refusals();

    // The verified layer of a completed file (nullptr while incomplete or for
    // files this fetcher doesn't handle).
    const std::vector<Hash32>* layer(size_t file_index) const;
    // Completed layers, moved out (file index, layer). Call once done().
    std::vector<std::pair<size_t, std::vector<Hash32>>> take_layers();

    // Peers that have outstanding requests.
    std::vector<u64> busy_peers() const;
    size_t in_flight(u64 peer) const;
    size_t in_flight() const;

    // Progress for the Swarm Doctor.
    size_t files_total() const { return files_.size(); }
    size_t files_done() const { return files_done_; }
    u64 hashes_total() const { return hashes_total_; }
    u64 hashes_done() const { return hashes_done_; }
    u32 rejects() const { return rejects_; }
    u32 timeouts() const { return timeouts_; }
    u32 invalid_responses() const { return invalid_; }

private:
    struct Refusal {
        u64 peer;
        TimePoint at;
    };
    struct Chunk {
        size_t file;               // index into files_
        wire::HashRequest req;
        u32 real = 0;              // hashes of the chunk inside the file (the rest is padding)
        bool done = false;
        u64 peer = 0;              // outstanding with (0 = none)
        TimePoint sent{};
        std::vector<u64> asked;    // peers ever sent this request (late answers are still welcome)
        std::vector<Refusal> refused;
    };
    struct FileState {
        File f;
        std::vector<size_t> twins;  // other files with the same pieces root and size (fetched once)
        u64 blocks = 0;
        u32 num_pieces = 0;
        std::vector<Hash32> layer;
        size_t chunks_left = 0;
        bool complete = false;
    };

    bool peer_has_any(const Chunk& c, const Bitfield* has) const;
    bool refused_recently(const Chunk& c, u64 peer, TimePoint now) const;
    Chunk* find_chunk(const wire::HashRequest& hdr);
    void release(Chunk& c);

    u32 piece_length_;
    Config cfg_;
    std::vector<FileState> files_;
    std::unordered_map<size_t, size_t> by_file_;  // torrent file index -> files_ index
    std::vector<Chunk> chunks_;
    std::vector<size_t> open_;  // chunks not done yet
    size_t cursor_ = 0;         // rotating start for pick()
    size_t files_done_ = 0;
    u64 hashes_total_ = 0, hashes_done_ = 0;
    u32 rejects_ = 0, timeouts_ = 0, invalid_ = 0;
};

}  // namespace mn::engine
