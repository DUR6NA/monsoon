#include "engine/hash_transfer.hpp"

#include <algorithm>

namespace mn::engine::hashes {

namespace merkle = storage::merkle;

namespace {
bool is_pow2(u64 v) { return v != 0 && (v & (v - 1)) == 0; }
}  // namespace

u32 tree_height(u64 file_blocks) { return merkle::log2_floor(merkle::next_pow2(std::max<u64>(file_blocks, 1))); }

u32 proof_hash_count(u32 length, u32 proof_layers) {
    const u32 implied = merkle::log2_floor(std::max<u32>(length, 1));
    return proof_layers + 1 > implied ? proof_layers + 1 - implied : 0;
}

std::string check_request(const wire::HashRequest& r, u64 file_blocks) {
    if (file_blocks == 0) return "the file is empty";
    const u32 height = tree_height(file_blocks);
    if (r.base_layer >= height) return "base layer is at or above the root";
    if (!is_pow2(r.length)) return "length is not a power of two";
    if (r.length > kMaxRequestLength) return "length is larger than 8192";
    if (r.index % r.length != 0) return "index is not a multiple of length";
    const u64 width = u64{1} << (height - r.base_layer);
    if (r.index >= width || r.length > width - r.index) return "range is outside the layer";
    if (r.proof_layers >= height - r.base_layer) return "proof reaches past the root";
    return {};
}

std::vector<wire::HashRequest> plan_piece_layer(const Hash32& pieces_root, u64 file_size, u32 piece_length) {
    std::vector<wire::HashRequest> out;
    if (piece_length < merkle::kBlockSize || !is_pow2(piece_length)) return out;
    const u64 blocks = merkle::num_blocks(file_size);
    const u64 per_piece = piece_length / merkle::kBlockSize;
    if (blocks <= per_piece) return out;
    const u64 pieces = (file_size + piece_length - 1) / piece_length;
    const u32 height = tree_height(blocks);
    const u32 base = merkle::piece_level(piece_length);
    for (u64 i = 0; i < pieces; i += kChunkLength) {
        // BEP 52: length >= 2 and a power of two; the tail chunk is padded.
        const u64 n = std::clamp<u64>(merkle::next_pow2(pieces - i), 2, kChunkLength);
        wire::HashRequest r;
        r.pieces_root = pieces_root;
        r.base_layer = base;
        r.index = static_cast<u32>(i);
        r.length = static_cast<u32>(n);
        r.proof_layers = height - base - 1;  // uncles all the way up to the root
        out.push_back(r);
    }
    return out;
}

std::string verify_response(const wire::HashRequest& req, std::span<const Hash32> hashes, const Hash32& pieces_root,
                            u64 file_blocks) {
    if (std::string why = check_request(req, file_blocks); !why.empty()) return why;
    const size_t uncles = proof_hash_count(req.length, req.proof_layers);
    if (hashes.size() != static_cast<size_t>(req.length) + uncles) return "wrong number of hashes";
    const u32 top = req.base_layer + std::max(req.proof_layers + 1, merkle::log2_floor(req.length));
    if (top != tree_height(file_blocks)) return "the proof doesn't reach the pieces root";
    if (!merkle::verify_proof(hashes.first(req.length), req.base_layer, req.index, hashes.subspan(req.length),
                              pieces_root, file_blocks))
        return "the hashes don't add up to the pieces root";
    return {};
}

bool split_hashes(ByteSpan payload, std::vector<Hash32>& out) {
    out.clear();
    if (payload.size() % 32 != 0) return false;
    out.reserve(payload.size() / 32);
    for (size_t off = 0; off < payload.size(); off += 32) out.push_back(Hash32::from_span(payload.subspan(off, 32)));
    return true;
}

bool build_response(const wire::HashRequest& req, const NodeFn& node, std::vector<Hash32>& out) {
    out.clear();
    if (!is_pow2(req.length)) return false;
    out.reserve(req.length + proof_hash_count(req.length, req.proof_layers));
    for (u64 i = 0; i < req.length; ++i) {
        auto h = node(req.base_layer, u64{req.index} + i);
        if (!h) return false;
        out.push_back(*h);
    }
    // One uncle per layer above the subtree the base hashes span: the sibling
    // of the base range's ancestor at layer base+i.
    for (u32 i = merkle::log2_floor(req.length); i <= req.proof_layers; ++i) {
        if (i >= 64) return false;
        auto h = node(req.base_layer + i, (u64{req.index} >> i) ^ 1);
        if (!h) return false;
        out.push_back(*h);
    }
    return true;
}

PieceSubtree::PieceSubtree(std::span<const Hash32> blocks, u64 piece_in_file, u32 top_layer)
    : piece_(piece_in_file), top_(top_layer) {
    if (blocks.empty() || top_layer > 31 || blocks.size() > (u64{1} << top_layer)) return;
    layers_.emplace_back(blocks.begin(), blocks.end());
    for (u32 level = 0; level < top_layer; ++level) {
        const auto& cur = layers_.back();
        std::vector<Hash32> next((cur.size() + 1) / 2);
        for (size_t i = 0; i < next.size(); ++i)
            next[i] = merkle::hash_pair(cur[2 * i], 2 * i + 1 < cur.size() ? cur[2 * i + 1] : merkle::pad_hash(level));
        layers_.push_back(std::move(next));
    }
}

std::optional<Hash32> PieceSubtree::node(u32 layer, u64 index) const {
    if (layers_.empty() || layer > top_) return std::nullopt;
    const u64 width = u64{1} << (top_ - layer);  // nodes of this piece at `layer`
    const u64 first = piece_ * width;
    if (index < first || index - first >= width) return std::nullopt;
    const u64 local = index - first;
    const auto& l = layers_[layer];
    return local < l.size() ? l[local] : merkle::pad_hash(layer);
}

}  // namespace mn::engine::hashes
