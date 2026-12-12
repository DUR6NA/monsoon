// BEP 52 hash transfer for Torrent: fetching piece layers that a magnet link's
// info dictionary doesn't carry, settling pieces that were downloaded before
// their layer arrived, and answering peers' hash requests.
//
// Which peers can exchange hashes: those on a v2 connection, i.e. the
// handshake ended up on the v2 (truncated SHA-256) info hash. That is every
// connection of a v2-only torrent. For hybrid torrents, connections start on
// the v1 hash with the BEP 52 reserved bit set; the receiving side upgrades by
// answering with the v2 hash (see Peer::on_handshake_info_hash). libtorrent
// only accepts hash messages on such connections and disconnects otherwise,
// so the reserved bit alone isn't enough.
#include <algorithm>
#include <format>

#include "base/log.hpp"
#include "engine/hash_transfer.hpp"
#include "engine/peer.hpp"
#include "engine/session.hpp"
#include "engine/torrent.hpp"
#include "engine/torrent_hashes.hpp"
#include "storage/merkle.hpp"

namespace mn::engine {

namespace merkle = storage::merkle;

namespace {
constexpr auto kRelaxAfter = std::chrono::seconds(15);  // then ask v2 peers even without data from the chunk
constexpr int kMaxDiskJobsPerPeer = 2;                    // block-hash reads per peer
constexpr int kMaxDiskJobs = 16;
constexpr size_t kBlockCacheSize = 8;
constexpr size_t kMaxTrees = 64;
constexpr size_t kMaxQueuedForHashes = 4u << 20;  // don't pile hash replies onto a stalled connection
}  // namespace

// ---------------------------------------------------------------------------
// Requesting piece layers
// ---------------------------------------------------------------------------
void Torrent::start_hash_transfer() {
    if (!info_ || !info_->is_v2()) return;
    // A btih-only magnet of a hybrid torrent: now we know the v2 hash too, so
    // handshakes advertise v2 and peers can upgrade the connection.
    if (!hashes_.v2 && hashes_.v1 && info_->info_hashes().v2) hashes_.v2 = info_->info_hashes().v2;
    if (!v2_) v2_ = std::make_unique<HashTransferState>();
    v2_->fetch.reset();
    v2_->pending.clear();
    v2_->trees.clear();
    v2_->file_by_root.clear();
    if (info_->has_all_piece_layers()) return;
    std::vector<PieceLayerFetcher::File> files;
    for (size_t i = 0; i < info_->files().size(); ++i) {
        const auto& f = info_->files()[i];
        if (f.pad || f.size <= info_->piece_length() || f.pieces_root.is_zero() || info_->piece_layer(i)) continue;
        files.push_back({i, f.pieces_root, f.size, info_->file_first_piece(i)});
    }
    if (files.empty()) return;
    v2_->fetch = std::make_unique<PieceLayerFetcher>(info_->piece_length(), std::move(files));
    v2_->fetch_started = session_.now();
    MN_INFO("torrent", "{}: fetching the piece hashes of {} file{} from peers", name_, v2_->fetch->files_total(),
            v2_->fetch->files_total() == 1 ? "" : "s");
}

void Torrent::hash_round(TimePoint now) {
    if (!v2_ || !v2_->fetch || !info_) return;
    PieceLayerFetcher& fetch = *v2_->fetch;
    for (u64 k : fetch.busy_peers()) {
        auto it = peers_.find(k);
        if (it == peers_.end() || it->second->closed() || !it->second->active()) fetch.on_peer_gone(k);
    }
    for (u64 k : fetch.expire(now)) MN_DEBUG("torrent", "{}: hash request to peer {} timed out", name_, k);
    if (!running_ || fetch.done()) return;

    std::vector<Peer*> cands;
    for (auto& [k, p] : peers_)
        if (p->active() && !p->closed() && p->v2_connection()) cands.push_back(p.get());
    if (cands.empty()) return;
    // Round-robin: every peer gets one request before anyone gets a second, so
    // the chunks spread over the swarm.
    auto pass = [&](bool relaxed) {
        for (size_t round = 0; round < 2; ++round) {
            bool any = false;
            for (Peer* p : cands) {
                if (fetch.in_flight(p->key()) > round) continue;
                auto req = fetch.pick(p->key(), p->is_seed() ? nullptr : &p->has(), now, relaxed);
                if (!req) continue;
                p->send_hash_request(*req);
                any = true;
            }
            if (!any) break;
        }
    };
    pass(false);
    // Nobody connected has data from the missing chunks (e.g. leechers that
    // started from the .torrent file): they may still have the hashes.
    if (fetch.in_flight() == 0 && now - v2_->fetch_started > kRelaxAfter) pass(true);
}

void Torrent::retry_hash_transfer() {
    if (!v2_ || !v2_->fetch) return;
    v2_->fetch->clear_refusals();
    v2_->fetch_started = session_.now();
    reannounce(false);
    hash_round(session_.now());
}

const std::vector<Hash32>* Torrent::known_piece_layer(size_t file_index) const {
    if (!info_) return nullptr;
    if (const auto* l = info_->piece_layer(file_index)) return l;
    if (v2_ && v2_->fetch) return v2_->fetch->layer(file_index);
    return nullptr;
}

bool Torrent::defer_v2_verdict(u32 piece, size_t file_index, const std::vector<Hash32>& block_hashes) {
    if (!v2_ || !v2_->fetch || block_hashes.empty() || !info_) return false;
    const auto& f = info_->files()[file_index];
    v2_->pending[piece] = merkle::piece_root(block_hashes, f.size, info_->piece_length());
    dirty_ = true;
    return true;
}

void Torrent::settle_deferred_pieces(size_t file_index) {
    if (!v2_ || v2_->pending.empty() || !info_ || !layout_) return;
    const auto* layer = known_piece_layer(file_index);
    if (!layer) return;
    auto range = layout_->file_piece_range(file_index);
    std::vector<std::pair<u32, Hash32>> todo;
    for (auto it = v2_->pending.lower_bound(range.first); it != v2_->pending.end() && it->first < range.end;) {
        todo.emplace_back(*it);
        it = v2_->pending.erase(it);
    }
    size_t passed = 0, failed = 0;
    for (const auto& [piece, root] : todo) {
        if (!picker_.is_hashing(piece)) continue;  // reset meanwhile (recheck)
        const u32 k = piece - range.first;
        const bool ok = k < layer->size() && (*layer)[k] == root;
        (ok ? passed : failed) += 1;
        apply_hash_verdict(piece, ok);
    }
    if (passed + failed > 0)
        MN_INFO("torrent", "{}: checked {} piece{} that arrived before their hashes: {} good, {} bad", name_,
                passed + failed, passed + failed == 1 ? "" : "s", passed, failed);
}

void Torrent::install_piece_layers() {
    if (!v2_ || !v2_->fetch || !v2_->fetch->done() || !info_) return;
    // Copy-on-write: a running recheck reads the old TorrentInfo on disk threads.
    auto updated = std::make_shared<TorrentInfo>(*info_);
    for (auto& [fi, layer] : v2_->fetch->take_layers())
        if (!updated->set_verified_piece_layer(fi, std::move(layer)))
            MN_WARN("torrent", "{}: couldn't store the piece hashes of file {}", name_, fi);
    v2_->fetch.reset();
    info_ = std::move(updated);
    for (size_t i = 0; i < info_->files().size(); ++i) settle_deferred_pieces(i);  // normally none left
    MN_INFO("torrent", "{}: all piece hashes received", name_);
    dirty_ = true;
    session_.on_metadata_received(*this);  // saves the .torrent, now with "piece layers", and the resume data
    if (v2_->recheck_when_complete) {
        v2_->recheck_when_complete = false;
        recheck();
    }
}

void Torrent::hash_transfer_on_check() {
    if (!v2_) return;
    v2_->pending.clear();  // the check decides about every piece again
    if (v2_->fetch && info_ && !info_->is_v1()) v2_->recheck_when_complete = true;
}

void Torrent::hash_transfer_facts(SwarmFacts& f, TimePoint now) const {
    if (!v2_ || !v2_->fetch) return;
    const PieceLayerFetcher& fetch = *v2_->fetch;
    f.fetching_piece_layers = true;
    f.piece_layer_files_total = static_cast<int>(fetch.files_total());
    f.piece_layer_files_done = static_cast<int>(fetch.files_done());
    f.piece_layer_hashes_total = fetch.hashes_total();
    f.piece_layer_hashes_done = fetch.hashes_done();
    f.piece_layer_requests = static_cast<int>(fetch.in_flight());
    f.piece_layer_refusals = static_cast<int>(fetch.rejects() + fetch.timeouts() + fetch.invalid_responses());
    f.pieces_awaiting_layers = static_cast<u32>(v2_->pending.size());
    f.seconds_fetching_piece_layers = std::chrono::duration_cast<Seconds>(now - v2_->fetch_started).count();
    f.seconds_since_piece_layer_progress =
        std::chrono::duration_cast<Seconds>(now - std::max(v2_->fetch_started, v2_->last_progress)).count();
    for (const auto& [k, p] : peers_)
        if (p->active() && !p->closed() && p->v2_connection()) ++f.v2_peers;
}

// ---------------------------------------------------------------------------
// Messages
// ---------------------------------------------------------------------------
void Torrent::on_hash_message(Peer& p, const wire::Message& m) {
    const TimePoint now = session_.now();
    switch (m.type) {
        case wire::MessageType::hash_request: serve_hash_request(p, m.hash); return;
        case wire::MessageType::hash_reject:
            if (v2_ && v2_->fetch) {
                v2_->fetch->on_reject(p.key(), m.hash, now);
                hash_round(now);
            }
            return;
        case wire::MessageType::hashes: break;
        default: return;
    }
    if (!v2_ || !v2_->fetch || !info_) return;  // nothing requested
    auto res = v2_->fetch->on_hashes(p.key(), m.hash, m.payload, now);
    switch (res.outcome) {
        case PieceLayerFetcher::Outcome::invalid: {
            MN_WARN("torrent", "{}: {} sent piece hashes that don't verify ({})", name_, p.endpoint().to_string(), res.why);
            // Counts like corrupt piece data: three strikes and the address is banned.
            peer_list_.mark_hashfail(p.endpoint());
            const PeerEntry* e = peer_list_.find(p.endpoint());
            if (e && e->banned) ++peers_banned_;
            p.disconnect(e && e->banned ? "sent invalid piece hashes (banned)" : "sent invalid piece hashes: " + res.why,
                         FailReason::protocol);
            break;
        }
        case PieceLayerFetcher::Outcome::unexpected: break;
        case PieceLayerFetcher::Outcome::accepted:
            v2_->last_progress = now;
            dirty_ = true;
            break;
        case PieceLayerFetcher::Outcome::file_complete:
            v2_->last_progress = now;
            dirty_ = true;
            for (size_t fi : res.completed) settle_deferred_pieces(fi);
            break;
    }
    if (v2_->fetch && v2_->fetch->done()) install_piece_layers();
    else hash_round(now);
}

// ---------------------------------------------------------------------------
// Serving
// ---------------------------------------------------------------------------
const storage::merkle::MerkleTree* Torrent::piece_layer_tree(size_t file_index) {
    if (auto it = v2_->trees.find(file_index); it != v2_->trees.end()) return &it->second;
    const auto* layer = known_piece_layer(file_index);
    if (!layer) return nullptr;
    const auto& f = info_->files()[file_index];
    auto tree = merkle::MerkleTree::build(*layer, merkle::piece_level(info_->piece_length()), merkle::num_blocks(f.size));
    if (tree.empty() || tree.root() != f.pieces_root) return nullptr;
    if (v2_->trees.size() >= kMaxTrees) v2_->trees.clear();
    return &v2_->trees.emplace(file_index, std::move(tree)).first->second;
}

void Torrent::serve_hash_request(Peer& p, const wire::HashRequest& req) {
    if (!info_ || !info_->is_v2()) {
        p.send_hash_reject(req);
        return;
    }
    if (!v2_) v2_ = std::make_unique<HashTransferState>();
    if (v2_->file_by_root.empty())
        for (size_t i = 0; i < info_->files().size(); ++i) {
            const auto& f = info_->files()[i];
            if (!f.pad && f.size > 0 && !f.pieces_root.is_zero()) v2_->file_by_root.emplace(f.pieces_root, i);
        }
    auto it = v2_->file_by_root.find(req.pieces_root);
    if (it == v2_->file_by_root.end()) {
        p.send_hash_reject(req);
        return;
    }
    const size_t fi = it->second;
    const FileInfo& f = info_->files()[fi];
    const u64 blocks = merkle::num_blocks(f.size);
    if (std::string why = hashes::check_request(req, blocks); !why.empty()) {
        MN_DEBUG("torrent", "{}: rejecting hash request from {}: {}", name_, p.endpoint().to_string(), why);
        p.send_hash_reject(req);
        return;
    }
    if (p.send_queue_bytes() > kMaxQueuedForHashes) {
        p.send_hash_reject(req);
        return;
    }
    const u32 plen = info_->piece_length();
    const u32 plevel = merkle::piece_level(plen);
    const u32 height = hashes::tree_height(blocks);
    const bool small = f.size <= plen;  // the whole file is one piece: no piece layer
    const bool uncles = hashes::proof_hash_count(req.length, req.proof_layers) > 0;
    const bool needs_tree = !small && (req.base_layer >= plevel || (uncles && req.base_layer + req.proof_layers >= plevel));
    const bool needs_blocks = small || req.base_layer < plevel;
    const merkle::MerkleTree* tree = needs_tree ? piece_layer_tree(fi) : nullptr;
    if (needs_tree && !tree) {
        p.send_hash_reject(req);  // we don't know this file's piece layer (yet)
        return;
    }
    if (!needs_blocks) {
        std::vector<Hash32> out;
        auto node = [&](u32 layer, u64 index) -> std::optional<Hash32> {
            if (layer < plevel) return std::nullopt;
            return tree->node(layer, index);
        };
        if (hashes::build_response(req, node, out)) p.send_hashes(req, out);
        else p.send_hash_reject(req);
        return;
    }
    // Below the piece layer: only within one piece we have, from its block
    // hashes (BEP 52: "hash blocks covering pieces which they have announced").
    const u32 top = small ? height : plevel;
    const u64 piece_leaves = u64{1} << top;
    const u64 first_leaf = u64{req.index} << req.base_layer;
    const u64 leaves = u64{req.length} << req.base_layer;
    const u64 piece_in_file = first_leaf / piece_leaves;
    if (first_leaf + leaves > (piece_in_file + 1) * piece_leaves) {
        p.send_hash_reject(req);  // spans several pieces
        return;
    }
    const u64 global = u64{info_->file_first_piece(fi)} + piece_in_file;
    if (global >= info_->num_pieces() || !picker_.have(static_cast<u32>(global)) || !has_storage_) {
        p.send_hash_reject(req);
        return;
    }
    const u32 piece = static_cast<u32>(global);
    for (const auto& c : v2_->block_cache)
        if (c.piece == piece) {
            answer_block_hash_request(p, req, fi, piece, c.hashes);
            return;
        }
    int& mine = v2_->disk_jobs[p.key()];
    if (mine >= kMaxDiskJobsPerPeer || v2_->disk_jobs_total >= kMaxDiskJobs) {
        p.send_hash_reject(req);
        return;
    }
    ++mine;
    ++v2_->disk_jobs_total;
    auto alive = session_.alive_token();
    const u64 key = p.key();
    session_.disk().async_block_hashes(storage_, piece, [this, alive, key, req, fi, piece](Error e, Hash20, std::vector<Hash32> bh) {
        if (!*alive || !v2_) return;
        if (auto j = v2_->disk_jobs.find(key); j != v2_->disk_jobs.end() && --j->second <= 0) v2_->disk_jobs.erase(j);
        --v2_->disk_jobs_total;
        auto pit = peers_.find(key);
        if (pit == peers_.end() || pit->second->closed()) return;
        Peer& peer = *pit->second;
        if (e || bh.empty()) {
            peer.send_hash_reject(req);
            return;
        }
        if (v2_->block_cache.size() >= kBlockCacheSize) v2_->block_cache.pop_front();
        v2_->block_cache.push_back({piece, bh});
        answer_block_hash_request(peer, req, fi, piece, bh);
    });
}

void Torrent::answer_block_hash_request(Peer& p, const wire::HashRequest& req, size_t fi, u32 piece,
                                        const std::vector<Hash32>& block_hashes) {
    if (!info_ || fi >= info_->files().size()) return;
    const FileInfo& f = info_->files()[fi];
    const u32 plevel = merkle::piece_level(info_->piece_length());
    const u64 blocks = merkle::num_blocks(f.size);
    const u32 height = hashes::tree_height(blocks);
    const bool small = f.size <= info_->piece_length();
    const u64 piece_in_file = piece - info_->file_first_piece(fi);
    hashes::PieceSubtree sub(block_hashes, piece_in_file, small ? height : plevel);
    // Only vouch for hashes of data that still matches what we verified.
    const Hash32* expected = nullptr;
    const auto* layer = small ? nullptr : known_piece_layer(fi);
    if (small) expected = &f.pieces_root;
    else if (layer && piece_in_file < layer->size()) expected = &(*layer)[piece_in_file];
    if (sub.empty() || (expected && sub.root() != *expected)) {
        MN_WARN("torrent", "{}: piece {} no longer matches its hash on disk", name_, piece);
        p.send_hash_reject(req);
        return;
    }
    const merkle::MerkleTree* tree = small ? nullptr : piece_layer_tree(fi);
    auto node = [&](u32 l, u64 index) -> std::optional<Hash32> {
        if (!small && l >= plevel) {
            if (!tree) return std::nullopt;
            return tree->node(l, index);
        }
        return sub.node(l, index);
    };
    std::vector<Hash32> out;
    if (hashes::build_response(req, node, out)) p.send_hashes(req, out);
    else p.send_hash_reject(req);
}

}  // namespace mn::engine
