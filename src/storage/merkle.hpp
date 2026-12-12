// BEP 52 merkle trees.
//
// Each file has a binary SHA-256 tree whose leaves are the hashes of its
// 16 KiB blocks (the last block may be short). The leaf count is rounded up to
// a power of two; missing leaves are 32 zero bytes, so a padding node at
// level k is pad_hash(k) = SHA-256(pad_hash(k-1) || pad_hash(k-1)).
// Level 0 is the leaf (block) level. The "piece layer" is the level whose
// nodes cover one piece (log2(piece_length / 16 KiB)); BEP 52 only stores it
// for files larger than one piece. All functions are pure and thread-safe.
#pragma once

#include <span>
#include <vector>

#include "base/hash.hpp"
#include "base/types.hpp"

namespace mn::storage::merkle {

inline constexpr u32 kBlockSize = 16 * 1024;
inline constexpr u32 kMaxLevel = 63;
// Upper bound on nodes served in one "hashes" response (requests are remote input).
inline constexpr u64 kMaxHashesPerRequest = 8192;

// Smallest power of two >= n (1 for n == 0).
u64 next_pow2(u64 n);
// floor(log2(n)) for n >= 1.
u32 log2_floor(u64 n);

// Hash of an all-padding subtree with root at `level` (level <= kMaxLevel).
const Hash32& pad_hash(u32 level);
Hash32 hash_pair(const Hash32& left, const Hash32& right);

// SHA-256 of each 16 KiB block of `data` (the last block may be short).
std::vector<Hash32> block_hashes(ByteSpan data);
// Number of 16 KiB blocks of a file of `size` bytes.
inline u64 num_blocks(u64 size) { return (size + kBlockSize - 1) / kBlockSize; }

// Root of a subtree whose bottom layer sits at `level` and holds `nodes`,
// padded with pad_hash(level) up to `width` nodes (a power of two >=
// nodes.size()).
Hash32 root(std::span<const Hash32> nodes, u64 width, u32 level = 0);

// Root of a whole file from its block hashes (zero hash for an empty file).
Hash32 file_root(std::span<const Hash32> blocks);

// Levels between the leaves and the piece layer.
inline u32 piece_level(u32 piece_length) { return log2_floor(piece_length / kBlockSize); }

// Piece-layer hashes of a file. Empty when the file fits in one piece (BEP 52
// sends no layer for those; their pieces_root is checked directly).
std::vector<Hash32> piece_layer(std::span<const Hash32> blocks, u32 piece_length);

// The hash the blocks of one piece reduce to: the piece-layer node for files
// larger than a piece, the file root for files that fit in one piece.
// `piece_blocks` are the hashes of that piece's blocks only.
Hash32 piece_root(std::span<const Hash32> piece_blocks, u64 file_size, u32 piece_length);
inline bool verify_piece(std::span<const Hash32> piece_blocks, const Hash32& expected, u64 file_size,
                         u32 piece_length) {
    return piece_root(piece_blocks, file_size, piece_length) == expected;
}

// Root of a file computed from its piece layer.
Hash32 root_from_piece_layer(std::span<const Hash32> layer, u64 file_size, u32 piece_length);
// Checks a received piece layer (count and hashes) against the file's root.
bool verify_piece_layer(std::span<const Hash32> layer, const Hash32& expected_root, u64 file_size,
                        u32 piece_length);

// BEP 52 "hashes" message: `base` = `length` hashes from `base_layer`
// starting at `index` (index a multiple of length, length a power of two),
// `uncles` = proof hashes going up from the subtree root. Returns the node the
// proof reaches and its position; the caller compares it with the root or a
// node it already trusts.
struct ProofNode {
    bool valid = false;
    Hash32 hash;
    u32 level = 0;
    u64 index = 0;
};
ProofNode proof_node(std::span<const Hash32> base, u32 base_layer, u64 index, std::span<const Hash32> uncles,
                     u64 file_blocks);
// Full verification against the file root (uncles must reach the root).
bool verify_proof(std::span<const Hash32> base, u32 base_layer, u64 index, std::span<const Hash32> uncles,
                  const Hash32& file_root, u64 file_blocks);

// A file's tree stored from `base_level` upward (level 0 = blocks, or the
// piece level when only the piece layer is known, as when seeding v2 data).
// Padding nodes are not stored.
class MerkleTree {
public:
    MerkleTree() = default;
    // `file_blocks` = number of 16 KiB blocks in the file (>= 1).
    static MerkleTree build(std::span<const Hash32> base, u32 base_level, u64 file_blocks);

    bool empty() const { return layers_.empty(); }
    const Hash32& root() const { return root_; }
    u32 height() const { return height_; }  // root level
    u32 base_level() const { return base_level_; }
    // Padded node count at `level`.
    u64 width(u32 level) const { return level > height_ ? 0 : (u64{1} << (height_ - level)); }
    // Node at (level, index); padding hash outside the stored nodes.
    Hash32 node(u32 level, u64 index) const;
    // Builds a "hashes" response: `length` nodes of `base_layer` from `index`,
    // followed by up to `proof_layers` uncle hashes (stopping below the root).
    // Returns false for requests this tree cannot answer.
    bool get_hashes(u32 base_layer, u64 index, u64 length, u32 proof_layers, std::vector<Hash32>& out) const;

private:
    std::vector<std::vector<Hash32>> layers_;  // layers_[k] = stored nodes at base_level_ + k
    Hash32 root_;
    u32 base_level_ = 0;
    u32 height_ = 0;
};

}  // namespace mn::storage::merkle
