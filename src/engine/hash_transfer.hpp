// BEP 52 hash transfer: the math behind "hash request", "hashes" and
// "hash reject" messages. Pure functions, no I/O; safe on any thread.
//
// Layers are numbered from the leaves: layer 0 holds the SHA-256 hashes of the
// 16 KiB blocks, the piece layer is log2(piece_length / 16 KiB), and the
// file's pieces root sits at layer height(file_blocks).
//
// Proof layers (BEP 52, and what libtorrent sends and expects): a request for
// `length` hashes at `base_layer` with `proof_layers` = P is answered with the
// `length` base hashes followed by one uncle hash per layer base+i for
// i = log2(length) .. P, lowest first. The first log2(length) uncles are
// implied by the base hashes themselves, so they are omitted but still
// counted: a response carries max(0, P + 1 - log2(length)) uncles. The top
// uncle sits at layer base+P, which must be below the root
// (P < height - base_layer).
#pragma once

#include <functional>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "base/hash.hpp"
#include "base/types.hpp"
#include "storage/merkle.hpp"
#include "wire/messages.hpp"

namespace mn::engine::hashes {

// BEP 52 says length SHOULD NOT exceed 512; libtorrent accepts up to 8192 so a
// whole 128 MiB piece's block hashes fit in one request.
inline constexpr u32 kMaxRequestLength = 8192;
// Piece-layer hashes per request (libtorrent uses the same chunk size).
inline constexpr u32 kChunkLength = 512;

// Layer of the root of a file with `file_blocks` 16 KiB blocks.
u32 tree_height(u64 file_blocks);
// Number of uncle hashes in a response to a request of `length` hashes with
// `proof_layers` (see above). `length` must be a power of two.
u32 proof_hash_count(u32 length, u32 proof_layers);

// Strict validation of a request (ours or a peer's) for a file with
// `file_blocks` blocks: base below the root, length a power of two and at
// most kMaxRequestLength, index a multiple of length, the range inside the
// (padded) layer, and the proof below the root. Returns an empty string when
// valid, otherwise the reason (for logs).
std::string check_request(const wire::HashRequest& req, u64 file_blocks);
inline bool valid_request(const wire::HashRequest& req, u64 file_blocks) { return check_request(req, file_blocks).empty(); }

// The requests that fetch a whole piece layer, `kChunkLength` hashes at a
// time, each with a proof all the way up to the pieces root so every
// response can be verified on its own. Empty for files that fit in one piece
// (they have no piece layer).
std::vector<wire::HashRequest> plan_piece_layer(const Hash32& pieces_root, u64 file_size, u32 piece_length);

// Verifies a "hashes" response to `req` (the header must already be known to
// match a request we sent) against the file's pieces root. On success, the
// base hashes are `hashes.first(req.length)`. Returns an empty string when
// valid, otherwise the reason.
std::string verify_response(const wire::HashRequest& req, std::span<const Hash32> hashes, const Hash32& pieces_root,
                            u64 file_blocks);

// Splits a "hashes" payload into 32-byte hashes (false if not a multiple of 32).
bool split_hashes(ByteSpan payload, std::vector<Hash32>& out);

// Node lookup for building responses: the hash at (layer, index), or nullopt
// when this side doesn't know it. Positions past the end of the file must
// return the padding hash of their layer.
using NodeFn = std::function<std::optional<Hash32>(u32 layer, u64 index)>;

// Builds the hashes for a valid request. False if some node is unknown (the
// caller then sends "hash reject").
bool build_response(const wire::HashRequest& req, const NodeFn& node, std::vector<Hash32>& out);

// The layers of one piece's subtree, from its block hashes (layer 0) up to
// the piece's root at `top_layer`, padded like the file tree. For a file that
// fits in one piece the subtree is the whole file tree.
class PieceSubtree {
public:
    PieceSubtree() = default;
    // `blocks` = block hashes of piece `piece_in_file` of the file (as
    // DiskIo computes them: the last block of the file may be short).
    // `top_layer` = piece layer, or the file's height when it fits in one piece.
    PieceSubtree(std::span<const Hash32> blocks, u64 piece_in_file, u32 top_layer);

    bool empty() const { return layers_.empty(); }
    const Hash32& root() const { return layers_.back()[0]; }
    u32 top_layer() const { return top_; }
    // Node at (layer, global index within the layer) if it lies inside this
    // piece's subtree and layer <= top_layer.
    std::optional<Hash32> node(u32 layer, u64 index) const;

private:
    std::vector<std::vector<Hash32>> layers_;
    u64 piece_ = 0;
    u32 top_ = 0;
};

}  // namespace mn::engine::hashes
