#include "storage/merkle.hpp"

#include <algorithm>
#include <array>
#include <bit>

#include "crypto/sha256.hpp"

namespace mn::storage::merkle {

u64 next_pow2(u64 n) {
    if (n <= 1) return 1;
    return u64{1} << (64 - std::countl_zero(n - 1));
}

u32 log2_floor(u64 n) { return n == 0 ? 0 : static_cast<u32>(63 - std::countl_zero(n)); }

Hash32 hash_pair(const Hash32& left, const Hash32& right) {
    crypto::Sha256 h;
    h.update(left.span());
    h.update(right.span());
    return h.finish();
}

const Hash32& pad_hash(u32 level) {
    static const std::array<Hash32, kMaxLevel + 1> table = [] {
        std::array<Hash32, kMaxLevel + 1> t{};
        for (u32 i = 1; i <= kMaxLevel; ++i) t[i] = hash_pair(t[i - 1], t[i - 1]);
        return t;
    }();
    return table[std::min(level, kMaxLevel)];
}

std::vector<Hash32> block_hashes(ByteSpan data) {
    std::vector<Hash32> out;
    out.reserve(num_blocks(data.size()));
    for (size_t off = 0; off < data.size(); off += kBlockSize)
        out.push_back(crypto::sha256(data.subspan(off, std::min<size_t>(kBlockSize, data.size() - off))));
    return out;
}

Hash32 root(std::span<const Hash32> nodes, u64 width, u32 level) {
    if (width < nodes.size()) width = next_pow2(nodes.size());
    width = next_pow2(width);
    if (nodes.empty()) return pad_hash(level + log2_floor(width));
    std::vector<Hash32> cur(nodes.begin(), nodes.end());
    while (width > 1) {
        size_t n = cur.size();
        size_t half = (n + 1) / 2;
        for (size_t i = 0; i < half; ++i) {
            const Hash32& l = cur[2 * i];
            const Hash32& r = 2 * i + 1 < n ? cur[2 * i + 1] : pad_hash(level);
            cur[i] = hash_pair(l, r);
        }
        cur.resize(half);
        width /= 2;
        ++level;
    }
    return cur[0];
}

Hash32 file_root(std::span<const Hash32> blocks) {
    if (blocks.empty()) return Hash32{};
    return root(blocks, next_pow2(blocks.size()), 0);
}

std::vector<Hash32> piece_layer(std::span<const Hash32> blocks, u32 piece_length) {
    const u64 bpp = std::max<u64>(1, piece_length / kBlockSize);
    std::vector<Hash32> out;
    if (blocks.size() <= bpp) return out;
    out.reserve((blocks.size() + bpp - 1) / bpp);
    for (size_t i = 0; i < blocks.size(); i += bpp)
        out.push_back(root(blocks.subspan(i, std::min<size_t>(bpp, blocks.size() - i)), bpp, 0));
    return out;
}

Hash32 piece_root(std::span<const Hash32> piece_blocks, u64 file_size, u32 piece_length) {
    const u64 bpp = std::max<u64>(1, piece_length / kBlockSize);
    const u64 nb = num_blocks(file_size);
    if (nb == 0) return Hash32{};
    if (nb <= bpp) return root(piece_blocks, next_pow2(nb), 0);
    return root(piece_blocks, bpp, 0);
}

Hash32 root_from_piece_layer(std::span<const Hash32> layer, u64 file_size, u32 piece_length) {
    const u64 bpp = std::max<u64>(1, piece_length / kBlockSize);
    const u64 nb = num_blocks(file_size);
    if (nb <= bpp) return layer.size() == 1 ? layer[0] : Hash32{};
    return root(layer, next_pow2(nb) / bpp, piece_level(piece_length));
}

bool verify_piece_layer(std::span<const Hash32> layer, const Hash32& expected_root, u64 file_size,
                        u32 piece_length) {
    const u64 bpp = std::max<u64>(1, piece_length / kBlockSize);
    const u64 nb = num_blocks(file_size);
    if (nb <= bpp) return false;  // no piece layer exists for such files
    if (layer.size() != (nb + bpp - 1) / bpp) return false;
    return root_from_piece_layer(layer, file_size, piece_length) == expected_root;
}

ProofNode proof_node(std::span<const Hash32> base, u32 base_layer, u64 index, std::span<const Hash32> uncles,
                     u64 file_blocks) {
    ProofNode r;
    const u64 width0 = next_pow2(std::max<u64>(file_blocks, 1));
    const u32 height = log2_floor(width0);
    const u64 len = base.size();
    if (len == 0 || (len & (len - 1)) != 0 || base_layer > height) return r;
    const u64 layer_width = width0 >> base_layer;
    if (index % len != 0 || index >= layer_width || len > layer_width - index) return r;
    Hash32 h = root(base, len, base_layer);
    u32 level = base_layer + log2_floor(len);
    u64 idx = index / len;
    for (const Hash32& u : uncles) {
        if (level >= height) return r;  // more proof than the tree is tall
        h = (idx & 1) ? hash_pair(u, h) : hash_pair(h, u);
        idx >>= 1;
        ++level;
    }
    r.valid = true;
    r.hash = h;
    r.level = level;
    r.index = idx;
    return r;
}

bool verify_proof(std::span<const Hash32> base, u32 base_layer, u64 index, std::span<const Hash32> uncles,
                  const Hash32& file_root_hash, u64 file_blocks) {
    ProofNode n = proof_node(base, base_layer, index, uncles, file_blocks);
    const u32 height = log2_floor(next_pow2(std::max<u64>(file_blocks, 1)));
    return n.valid && n.level == height && n.hash == file_root_hash;
}

MerkleTree MerkleTree::build(std::span<const Hash32> base, u32 base_level, u64 file_blocks) {
    MerkleTree t;
    const u64 width0 = next_pow2(std::max<u64>(file_blocks, 1));
    t.height_ = log2_floor(width0);
    if (base_level > t.height_) return t;
    if (base.size() > (width0 >> base_level)) return t;
    t.base_level_ = base_level;
    t.layers_.emplace_back(base.begin(), base.end());
    for (u32 level = base_level; level < t.height_; ++level) {
        const auto& cur = t.layers_.back();
        std::vector<Hash32> next((cur.size() + 1) / 2);
        for (size_t i = 0; i < next.size(); ++i)
            next[i] = hash_pair(cur[2 * i], 2 * i + 1 < cur.size() ? cur[2 * i + 1] : pad_hash(level));
        t.layers_.push_back(std::move(next));
    }
    t.root_ = t.layers_.back().empty() ? pad_hash(t.height_) : t.layers_.back()[0];
    return t;
}

Hash32 MerkleTree::node(u32 level, u64 index) const {
    if (layers_.empty() || level < base_level_ || level > height_) return Hash32{};
    const auto& layer = layers_[level - base_level_];
    if (index < layer.size()) return layer[index];
    return pad_hash(level);
}

bool MerkleTree::get_hashes(u32 base_layer, u64 index, u64 length, u32 proof_layers,
                            std::vector<Hash32>& out) const {
    out.clear();
    if (layers_.empty() || base_layer < base_level_ || base_layer > height_) return false;
    if (length == 0 || (length & (length - 1)) != 0 || length > kMaxHashesPerRequest) return false;
    const u64 w = width(base_layer);
    if (index % length != 0 || index >= w || length > w - index) return false;
    out.reserve(length + proof_layers);
    for (u64 i = 0; i < length; ++i) out.push_back(node(base_layer, index + i));
    u32 level = base_layer + log2_floor(length);
    u64 idx = index / length;
    for (u32 i = 0; i < proof_layers && level < height_; ++i) {
        out.push_back(node(level, idx ^ 1));
        idx >>= 1;
        ++level;
    }
    return true;
}

}  // namespace mn::storage::merkle
