#include "engine/hash_fetch.hpp"

#include <algorithm>
#include <unordered_map>

#include "engine/hash_transfer.hpp"
#include "storage/merkle.hpp"

namespace mn::engine {

namespace {
constexpr size_t kMaxAsked = 16;
constexpr size_t kMaxRefusals = 64;
}  // namespace

PieceLayerFetcher::PieceLayerFetcher(u32 piece_length, std::vector<File> files, Config cfg)
    : piece_length_(piece_length), cfg_(cfg) {
    std::unordered_map<Hash32, size_t> by_root;
    for (auto& f : files) {
        auto reqs = hashes::plan_piece_layer(f.pieces_root, f.size, piece_length_);
        if (reqs.empty()) continue;  // fits in one piece: nothing to fetch
        if (auto twin = by_root.find(f.pieces_root);
            twin != by_root.end() && files_[twin->second].f.size == f.size) {  // identical file: one download
            files_[twin->second].twins.push_back(f.file_index);
            by_file_[f.file_index] = twin->second;
            continue;
        }
        by_root.emplace(f.pieces_root, files_.size());
        by_file_[f.file_index] = files_.size();
        FileState fs;
        fs.f = f;
        fs.blocks = storage::merkle::num_blocks(f.size);
        fs.num_pieces = static_cast<u32>((f.size + piece_length_ - 1) / piece_length_);
        fs.layer.assign(fs.num_pieces, Hash32{});
        fs.chunks_left = reqs.size();
        hashes_total_ += fs.num_pieces;
        const size_t fi = files_.size();
        files_.push_back(std::move(fs));
        for (const auto& r : reqs) {
            Chunk c;
            c.file = fi;
            c.req = r;
            c.real = std::min(r.length, files_[fi].num_pieces - r.index);
            open_.push_back(chunks_.size());
            chunks_.push_back(std::move(c));
        }
    }
}

bool PieceLayerFetcher::peer_has_any(const Chunk& c, const Bitfield* has) const {
    if (!has) return true;  // seed
    const u32 first = files_[c.file].f.first_piece + c.req.index;
    const size_t end = std::min<size_t>(static_cast<size_t>(first) + c.real, has->size());
    for (size_t p = first; p < end; ++p)
        if (has->get(p)) return true;
    return false;
}

bool PieceLayerFetcher::refused_recently(const Chunk& c, u64 peer, TimePoint now) const {
    for (const auto& r : c.refused)
        if (r.peer == peer && now - r.at < cfg_.refuse_backoff) return true;
    return false;
}

std::optional<wire::HashRequest> PieceLayerFetcher::pick(u64 peer, const Bitfield* peer_has, TimePoint now,
                                                         bool relaxed) {
    if (peer == 0 || open_.empty() || in_flight(peer) >= cfg_.max_per_peer) return std::nullopt;
    const size_t n = open_.size();
    for (size_t k = 0; k < n; ++k) {
        const size_t slot = (cursor_ + k) % n;
        Chunk& c = chunks_[open_[slot]];
        if (c.done || c.peer != 0) continue;
        if (refused_recently(c, peer, now)) continue;
        if (!relaxed && !peer_has_any(c, peer_has)) continue;
        c.peer = peer;
        c.sent = now;
        if (std::find(c.asked.begin(), c.asked.end(), peer) == c.asked.end()) {
            if (c.asked.size() >= kMaxAsked) c.asked.erase(c.asked.begin());
            c.asked.push_back(peer);
        }
        cursor_ = (slot + 1) % n;  // the next peer starts after this chunk: spreads chunks over peers
        return c.req;
    }
    return std::nullopt;
}

PieceLayerFetcher::Chunk* PieceLayerFetcher::find_chunk(const wire::HashRequest& hdr) {
    // Chunks are few (one per 512 pieces); the header must match a planned
    // request exactly (root, layer, index, length and proof layers).
    for (size_t i : open_) {
        Chunk& c = chunks_[i];
        if (c.req == hdr) return &c;
    }
    return nullptr;
}

void PieceLayerFetcher::release(Chunk& c) {
    c.peer = 0;
    c.sent = {};
}

PieceLayerFetcher::Result PieceLayerFetcher::on_hashes(u64 peer, const wire::HashRequest& hdr, ByteSpan payload,
                                                       TimePoint now) {
    (void)now;
    Result res;
    Chunk* c = find_chunk(hdr);
    if (!c || c->done) return res;  // unexpected
    if (std::find(c->asked.begin(), c->asked.end(), peer) == c->asked.end()) return res;  // we never asked this peer
    FileState& fs = files_[c->file];
    std::vector<Hash32> list;
    std::string why;
    if (!hashes::split_hashes(payload, list)) why = "payload is not a whole number of hashes";
    else why = hashes::verify_response(c->req, list, fs.f.pieces_root, fs.blocks);
    if (!why.empty()) {
        ++invalid_;
        if (c->peer == peer) release(*c);
        if (c->refused.size() >= kMaxRefusals) c->refused.erase(c->refused.begin());
        c->refused.push_back({peer, now});
        res.outcome = Outcome::invalid;
        res.why = std::move(why);
        return res;
    }
    // Verified against the pieces root: keep the hashes inside the file.
    std::copy_n(list.begin(), c->real, fs.layer.begin() + c->req.index);
    c->done = true;
    c->peer = 0;
    c->asked.clear();
    c->refused.clear();
    hashes_done_ += c->real;
    const size_t idx = static_cast<size_t>(c - chunks_.data());
    open_.erase(std::find(open_.begin(), open_.end(), idx));
    if (cursor_ >= open_.size()) cursor_ = 0;
    res.outcome = Outcome::accepted;
    if (--fs.chunks_left == 0) {
        fs.complete = true;
        ++files_done_;
        res.outcome = Outcome::file_complete;
        res.completed.push_back(fs.f.file_index);
        res.completed.insert(res.completed.end(), fs.twins.begin(), fs.twins.end());
    }
    return res;
}

void PieceLayerFetcher::on_reject(u64 peer, const wire::HashRequest& hdr, TimePoint now) {
    Chunk* c = find_chunk(hdr);
    if (!c || c->done || c->peer != peer) return;
    ++rejects_;
    release(*c);
    if (c->refused.size() >= kMaxRefusals) c->refused.erase(c->refused.begin());
    c->refused.push_back({peer, now});
}

void PieceLayerFetcher::on_peer_gone(u64 peer) {
    for (size_t i : open_)
        if (chunks_[i].peer == peer) release(chunks_[i]);
}

std::vector<u64> PieceLayerFetcher::expire(TimePoint now) {
    std::vector<u64> slow;
    for (size_t i : open_) {
        Chunk& c = chunks_[i];
        if (c.peer == 0 || now - c.sent < cfg_.timeout) continue;
        ++timeouts_;
        if (std::find(slow.begin(), slow.end(), c.peer) == slow.end()) slow.push_back(c.peer);
        if (c.refused.size() >= kMaxRefusals) c.refused.erase(c.refused.begin());
        c.refused.push_back({c.peer, now});
        release(c);
    }
    return slow;
}

void PieceLayerFetcher::clear_refusals() {
    for (size_t i : open_) chunks_[i].refused.clear();
}

const std::vector<Hash32>* PieceLayerFetcher::layer(size_t file_index) const {
    auto it = by_file_.find(file_index);
    if (it == by_file_.end()) return nullptr;
    const FileState& fs = files_[it->second];
    return fs.complete ? &fs.layer : nullptr;
}

std::vector<std::pair<size_t, std::vector<Hash32>>> PieceLayerFetcher::take_layers() {
    std::vector<std::pair<size_t, std::vector<Hash32>>> out;
    for (auto& fs : files_) {
        if (!fs.complete) continue;
        for (size_t t : fs.twins) out.emplace_back(t, fs.layer);
        out.emplace_back(fs.f.file_index, std::move(fs.layer));
        fs.complete = false;  // moved out
    }
    return out;
}

std::vector<u64> PieceLayerFetcher::busy_peers() const {
    std::vector<u64> out;
    for (size_t i : open_) {
        u64 p = chunks_[i].peer;
        if (p != 0 && std::find(out.begin(), out.end(), p) == out.end()) out.push_back(p);
    }
    return out;
}

size_t PieceLayerFetcher::in_flight(u64 peer) const {
    size_t n = 0;
    for (size_t i : open_)
        if (chunks_[i].peer == peer) ++n;
    return n;
}

size_t PieceLayerFetcher::in_flight() const {
    size_t n = 0;
    for (size_t i : open_)
        if (chunks_[i].peer != 0) ++n;
    return n;
}

}  // namespace mn::engine
