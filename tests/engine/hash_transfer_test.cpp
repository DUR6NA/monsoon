// BEP 52 hash transfer: request planning and validation, building and
// verifying "hashes" responses (including hostile ones), and the piece-layer
// fetcher's scheduling.
#include <random>

#include "base/test.hpp"
#include "crypto/sha256.hpp"
#include "engine/hash_fetch.hpp"
#include "engine/health.hpp"
#include "engine/hash_transfer.hpp"
#include "engine/metainfo.hpp"
#include "storage/merkle.hpp"

using namespace mn;
using namespace mn::engine;
namespace merkle = mn::storage::merkle;

namespace {

std::vector<Hash32> random_hashes(std::mt19937_64& rng, size_t n) {
    std::vector<Hash32> v(n);
    for (auto& h : v)
        for (auto& b : h.bytes) b = static_cast<u8>(rng());
    return v;
}

// A synthetic v2 file: random block hashes stand in for SHA-256 of the data.
struct File {
    u32 piece_length;
    u64 size;
    std::vector<Hash32> blocks;
    std::vector<Hash32> layer;
    Hash32 root;
    merkle::MerkleTree tree;        // whole tree from the leaves
    merkle::MerkleTree layer_tree;  // from the piece layer up (what a seed with a .torrent has)

    File(u32 plen, u64 sz, u64 seed) : piece_length(plen), size(sz) {
        std::mt19937_64 rng(seed);
        blocks = random_hashes(rng, merkle::num_blocks(size));
        layer = merkle::piece_layer(blocks, piece_length);
        root = merkle::file_root(blocks);
        tree = merkle::MerkleTree::build(blocks, 0, blocks.size());
        if (!layer.empty())
            layer_tree = merkle::MerkleTree::build(layer, merkle::piece_level(piece_length), blocks.size());
    }
    u64 num_blocks() const { return blocks.size(); }
    u32 num_pieces() const { return static_cast<u32>((size + piece_length - 1) / piece_length); }
    hashes::NodeFn full_nodes() const {
        return [this](u32 layer, u64 index) -> std::optional<Hash32> {
            if (layer > tree.height()) return std::nullopt;
            return tree.node(layer, index);
        };
    }
    hashes::NodeFn layer_nodes() const {
        return [this](u32 l, u64 index) -> std::optional<Hash32> {
            if (l < merkle::piece_level(piece_length) || l > layer_tree.height()) return std::nullopt;
            return layer_tree.node(l, index);
        };
    }
    Bytes payload(const std::vector<Hash32>& hs) const {
        Bytes b;
        for (const auto& h : hs) b.insert(b.end(), h.bytes.begin(), h.bytes.end());
        return b;
    }
};

wire::HashRequest req(const Hash32& root, u32 base, u32 index, u32 length, u32 proof) {
    wire::HashRequest r;
    r.pieces_root = root;
    r.base_layer = base;
    r.index = index;
    r.length = length;
    r.proof_layers = proof;
    return r;
}

}  // namespace

TEST(hash_proof_count_matches_bep52) {
    // "the first log2(length)-1 proof layers are omitted" but still counted.
    CHECK_EQ(hashes::proof_hash_count(512, 9), 1u);   // libtorrent: subtree root's sibling
    CHECK_EQ(hashes::proof_hash_count(512, 8), 0u);
    CHECK_EQ(hashes::proof_hash_count(512, 10), 2u);
    CHECK_EQ(hashes::proof_hash_count(2, 0), 0u);
    CHECK_EQ(hashes::proof_hash_count(2, 3), 3u);
    CHECK_EQ(hashes::proof_hash_count(1, 0), 1u);     // libtorrent's tail chunk of one hash
    CHECK_EQ(hashes::proof_hash_count(4, 1), 0u);
    CHECK_EQ(hashes::tree_height(1), 0u);
    CHECK_EQ(hashes::tree_height(2), 1u);
    CHECK_EQ(hashes::tree_height(5), 3u);
}

TEST(hash_plan_piece_layer) {
    const u32 plen = 4 * merkle::kBlockSize;  // piece layer = 2
    // One piece or less: no layer to fetch.
    CHECK(hashes::plan_piece_layer(Hash32{}, plen, plen).empty());
    CHECK(hashes::plan_piece_layer(Hash32{}, 10, plen).empty());
    // 1500 pieces: chunks of 512 with full proofs; the tail padded to a power of two.
    File f(plen, u64{plen} * 1499 + 5, 1);
    auto plan = hashes::plan_piece_layer(f.root, f.size, plen);
    REQUIRE(plan.size() == 3);
    const u32 height = hashes::tree_height(f.num_blocks());
    for (size_t i = 0; i < plan.size(); ++i) {
        const auto& r = plan[i];
        CHECK(r.pieces_root == f.root);
        CHECK_EQ(r.base_layer, 2u);
        CHECK_EQ(r.index, static_cast<u32>(i * 512));
        CHECK_EQ(r.length, 512u);
        CHECK_EQ(r.proof_layers, height - 2 - 1);
        CHECK(hashes::valid_request(r, f.num_blocks()));
    }
    // 513 pieces: the second chunk holds one real hash but asks for two (BEP 52: length >= 2).
    File g(plen, u64{plen} * 513, 2);
    plan = hashes::plan_piece_layer(g.root, g.size, plen);
    REQUIRE(plan.size() == 2);
    CHECK_EQ(plan[1].index, 512u);
    CHECK_EQ(plan[1].length, 2u);
    CHECK(hashes::valid_request(plan[1], g.num_blocks()));
    // 3 pieces: one request for the whole (padded) layer, no uncles needed.
    File h(plen, u64{plen} * 2 + 1, 3);
    plan = hashes::plan_piece_layer(h.root, h.size, plen);
    REQUIRE(plan.size() == 1);
    CHECK_EQ(plan[0].length, 4u);
    CHECK_EQ(hashes::proof_hash_count(plan[0].length, plan[0].proof_layers), 0u);
    // 16 KiB pieces: the piece layer is the block layer.
    File k(merkle::kBlockSize, 100 * 16384 + 1, 4);
    plan = hashes::plan_piece_layer(k.root, k.size, merkle::kBlockSize);
    REQUIRE(plan.size() == 1);
    CHECK_EQ(plan[0].base_layer, 0u);
    CHECK_EQ(plan[0].length, 128u);
}

TEST(hash_request_validation_is_strict) {
    File f(4 * merkle::kBlockSize, 1000 * 16384 + 7, 5);  // 1001 blocks -> height 10, 1024 leaves
    const u64 nb = f.num_blocks();
    CHECK(hashes::valid_request(req(f.root, 0, 0, 2, 0), nb));
    CHECK(hashes::valid_request(req(f.root, 2, 0, 256, 7), nb));         // whole piece layer
    CHECK(hashes::valid_request(req(f.root, 0, 1022, 2, 8), nb));        // last pair, proof to below the root
    CHECK(hashes::valid_request(req(f.root, 0, 3, 1, 0), nb));           // length 1 (libtorrent sends it)
    CHECK(!hashes::valid_request(req(f.root, 10, 0, 1, 0), nb));         // the root layer
    CHECK(!hashes::valid_request(req(f.root, 40, 0, 2, 0), nb));         // far above it
    CHECK(!hashes::valid_request(req(f.root, 0, 0, 0, 0), nb));          // zero length
    CHECK(!hashes::valid_request(req(f.root, 0, 0, 3, 0), nb));          // not a power of two
    CHECK(!hashes::valid_request(req(f.root, 0, 0, 16384, 0), nb));      // more than 8192
    CHECK(!hashes::valid_request(req(f.root, 0, 2, 4, 0), nb));          // misaligned index
    CHECK(!hashes::valid_request(req(f.root, 0, 1024, 2, 0), nb));       // out of range
    CHECK(!hashes::valid_request(req(f.root, 0, 0xFFFFFFFEu, 2, 0), nb));  // out of range, near overflow
    CHECK(!hashes::valid_request(req(f.root, 2, 254, 4, 0), nb));        // runs past the layer
    CHECK(!hashes::valid_request(req(f.root, 0, 0, 2, 10), nb));         // proof past the root
    CHECK(!hashes::valid_request(req(f.root, 0, 0, 2, 0xFFFFFFFFu), nb));
    CHECK(!hashes::valid_request(req(f.root, 0, 0, 2, 0), 0));           // empty file
    CHECK(!hashes::valid_request(req(f.root, 0, 0, 2, 0), 1));           // one block: only a root
}

TEST(hash_build_and_verify_every_request) {
    // Exhaustive over a small tree: every valid (base, index, length, proof)
    // builds a response of the right size that verifies when it reaches the root.
    File f(2 * merkle::kBlockSize, 21 * 16384 + 100, 6);  // 22 blocks -> 32 leaves, height 5
    const u64 nb = f.num_blocks();
    const u32 height = hashes::tree_height(nb);
    int verified = 0;
    for (u32 base = 0; base < height; ++base)
        for (u32 len = 1; len <= (1u << (height - base)); len *= 2)
            for (u32 index = 0; index < (1u << (height - base)); index += len)
                for (u32 proof = 0; proof < height - base; ++proof) {
                    auto r = req(f.root, base, index, len, proof);
                    REQUIRE(hashes::valid_request(r, nb));
                    std::vector<Hash32> out;
                    REQUIRE(hashes::build_response(r, f.full_nodes(), out));
                    CHECK_EQ(out.size(), size_t{len} + hashes::proof_hash_count(len, proof));
                    for (u32 i = 0; i < len; ++i) CHECK(out[i] == f.tree.node(base, index + i));
                    const bool full = base + std::max(proof + 1, merkle::log2_floor(len)) == height;
                    CHECK_EQ(hashes::verify_response(r, out, f.root, nb).empty(), full);
                    verified += full ? 1 : 0;
                }
    CHECK(verified > 50);
}

TEST(hash_serving_from_piece_layer_matches_full_tree) {
    // A seed that only has the piece layer (from the .torrent) answers piece-
    // layer requests exactly like the full tree would.
    const u32 plen = 4 * merkle::kBlockSize;
    File f(plen, u64{plen} * 700 + 3, 7);
    for (const auto& r : hashes::plan_piece_layer(f.root, f.size, plen)) {
        std::vector<Hash32> a, b;
        REQUIRE(hashes::build_response(r, f.layer_nodes(), a));
        REQUIRE(hashes::build_response(r, f.full_nodes(), b));
        CHECK(a == b);
        CHECK(hashes::verify_response(r, a, f.root, f.num_blocks()).empty());
    }
    // Below the piece layer it can't answer on its own.
    std::vector<Hash32> out;
    CHECK(!hashes::build_response(req(f.root, 0, 0, 4, 9), f.layer_nodes(), out));
}

TEST(hash_block_requests_from_piece_subtree) {
    // libtorrent asks for a piece's block hashes (base 0, length = blocks per
    // piece): the piece's own block hashes plus uncles from the layer tree.
    const u32 plen = 8 * merkle::kBlockSize;  // piece layer 3
    File f(plen, u64{plen} * 9 + 5 * 16384 + 1, 8);  // 10 pieces, the last one short
    const u32 plevel = 3;
    const u32 height = hashes::tree_height(f.num_blocks());
    for (u32 p = 0; p < f.num_pieces(); ++p) {
        const size_t first = size_t{p} * 8;
        std::vector<Hash32> pb(f.blocks.begin() + static_cast<std::ptrdiff_t>(first),
                               f.blocks.begin() + static_cast<std::ptrdiff_t>(std::min(first + 8, f.blocks.size())));
        hashes::PieceSubtree sub(pb, p, plevel);
        REQUIRE(!sub.empty());
        CHECK(sub.root() == f.layer[p]);
        auto node = [&](u32 l, u64 index) -> std::optional<Hash32> {
            if (l >= plevel) return f.layer_tree.node(l, index);
            return sub.node(l, index);
        };
        auto r = req(f.root, 0, p * 8, 8, height - 1);
        std::vector<Hash32> out, ref;
        REQUIRE(hashes::build_response(r, node, out));
        REQUIRE(hashes::build_response(r, f.full_nodes(), ref));
        CHECK(out == ref);
        CHECK(hashes::verify_response(r, out, f.root, f.num_blocks()).empty());
        // Two blocks inside the piece, uncles from inside the piece and above it.
        auto r2 = req(f.root, 0, p * 8 + 2, 2, height - 1);
        REQUIRE(hashes::build_response(r2, node, out));
        CHECK(hashes::verify_response(r2, out, f.root, f.num_blocks()).empty());
        // Nodes of another piece are not in this subtree.
        CHECK(!sub.node(0, (p + 1) * 8).has_value());
    }
    // A file that fits in one piece: the subtree is the whole tree.
    File s(plen, 5 * 16384 + 3, 9);
    hashes::PieceSubtree whole(s.blocks, 0, hashes::tree_height(s.num_blocks()));
    CHECK(whole.root() == s.root);
    std::vector<Hash32> out;
    auto r = req(s.root, 0, 0, 2, 2);
    REQUIRE(hashes::build_response(r, [&](u32 l, u64 i) { return whole.node(l, i); }, out));
    CHECK(hashes::verify_response(r, out, s.root, s.num_blocks()).empty());
}

TEST(hash_verify_rejects_malicious_responses) {
    const u32 plen = 4 * merkle::kBlockSize;
    File f(plen, u64{plen} * 1500, 10);
    const u64 nb = f.num_blocks();
    auto plan = hashes::plan_piece_layer(f.root, f.size, plen);
    REQUIRE(plan.size() == 3);
    const auto& r = plan[1];
    std::vector<Hash32> good;
    REQUIRE(hashes::build_response(r, f.layer_nodes(), good));
    REQUIRE(hashes::verify_response(r, good, f.root, nb).empty());

    // Wrong length: a hash missing, one extra, nothing at all.
    auto shorter = good;
    shorter.pop_back();
    CHECK(!hashes::verify_response(r, shorter, f.root, nb).empty());
    auto longer = good;
    longer.push_back(Hash32{});
    CHECK(!hashes::verify_response(r, longer, f.root, nb).empty());
    CHECK(!hashes::verify_response(r, {}, f.root, nb).empty());
    // Tampered base hash, tampered uncle, uncles swapped.
    auto bad_base = good;
    bad_base[17].bytes[3] ^= 1;
    CHECK(!hashes::verify_response(r, bad_base, f.root, nb).empty());
    auto bad_uncle = good;
    bad_uncle.back().bytes[0] ^= 0x80;
    CHECK(!hashes::verify_response(r, bad_uncle, f.root, nb).empty());
    if (good.size() >= r.length + 2) {
        auto swapped = good;
        std::swap(swapped[r.length], swapped[r.length + 1]);
        CHECK(!hashes::verify_response(r, swapped, f.root, nb).empty());
    }
    // Hashes of another chunk presented as this one.
    std::vector<Hash32> other;
    REQUIRE(hashes::build_response(plan[0], f.layer_nodes(), other));
    CHECK(!hashes::verify_response(r, other, f.root, nb).empty());
    // Right hashes, wrong root (another file's).
    File g(plen, f.size, 11);
    CHECK(!hashes::verify_response(r, good, g.root, nb).empty());
    // A header that isn't a valid request at all.
    auto oob = r;
    oob.index = 4096;
    CHECK(!hashes::verify_response(oob, good, f.root, nb).empty());
    auto shallow = r;
    shallow.proof_layers = 0;  // a short proof can't be checked against the root
    std::vector<Hash32> partial;
    REQUIRE(hashes::build_response(shallow, f.layer_nodes(), partial));
    CHECK(!hashes::verify_response(shallow, partial, f.root, nb).empty());
    // A forged layer whose padding was altered still has to match the root.
    auto tail = plan[2];
    std::vector<Hash32> t;
    REQUIRE(hashes::build_response(tail, f.layer_nodes(), t));
    CHECK(hashes::verify_response(tail, t, f.root, nb).empty());
    t[tail.length - 1] = Hash32{};  // past the end of the file: must be the padding hash
    CHECK(!hashes::verify_response(tail, t, f.root, nb).empty());
}

TEST(hash_split_payload) {
    std::vector<Hash32> out;
    Bytes b(64, 7);
    CHECK(hashes::split_hashes(ByteSpan(b), out));
    CHECK_EQ(out.size(), size_t{2});
    b.push_back(1);
    CHECK(!hashes::split_hashes(ByteSpan(b), out));
    CHECK(out.empty());
}

TEST(hash_fetcher_downloads_and_verifies_layers) {
    const u32 plen = 4 * merkle::kBlockSize;
    File a(plen, u64{plen} * 1200 + 9, 20);  // 3 chunks
    File b(plen, u64{plen} * 7, 21);         // 1 chunk
    std::vector<PieceLayerFetcher::File> files = {{0, a.root, a.size, 0}, {2, b.root, b.size, a.num_pieces()}};
    PieceLayerFetcher fetch(plen, files);
    CHECK_EQ(fetch.files_total(), size_t{2});
    CHECK_EQ(fetch.hashes_total(), u64{a.num_pieces()} + b.num_pieces());
    CHECK(!fetch.done());
    CHECK(fetch.layer(0) == nullptr);
    TimePoint now{};
    std::vector<size_t> completed;
    int rounds = 0;
    while (!fetch.done() && rounds++ < 20) {
        for (u64 peer : {1, 2}) {
            auto r = fetch.pick(peer, nullptr, now);
            if (!r) continue;
            const File& f = r->pieces_root == a.root ? a : b;
            std::vector<Hash32> resp;
            REQUIRE(hashes::build_response(*r, f.layer_nodes(), resp));
            Bytes pl = f.payload(resp);
            auto res = fetch.on_hashes(peer, *r, ByteSpan(pl), now);
            CHECK(res.outcome == PieceLayerFetcher::Outcome::accepted ||
                  res.outcome == PieceLayerFetcher::Outcome::file_complete);
            completed.insert(completed.end(), res.completed.begin(), res.completed.end());
        }
    }
    REQUIRE(fetch.done());
    CHECK_EQ(completed.size(), size_t{2});
    REQUIRE(fetch.layer(0) != nullptr);
    CHECK(*fetch.layer(0) == a.layer);
    REQUIRE(fetch.layer(2) != nullptr);
    CHECK(*fetch.layer(2) == b.layer);
    CHECK_EQ(fetch.hashes_done(), fetch.hashes_total());
    // The assembled layers check out against the roots like a .torrent's would.
    CHECK(merkle::verify_piece_layer(a.layer, a.root, a.size, plen));
    auto layers = fetch.take_layers();
    CHECK_EQ(layers.size(), size_t{2});
}

TEST(hash_fetcher_handles_hostile_and_slow_peers) {
    const u32 plen = 4 * merkle::kBlockSize;
    File a(plen, u64{plen} * 600, 30);  // 2 chunks
    PieceLayerFetcher::Config cfg;
    cfg.timeout = std::chrono::seconds(30);
    cfg.refuse_backoff = std::chrono::seconds(60);
    cfg.max_per_peer = 1;
    PieceLayerFetcher fetch(plen, {{0, a.root, a.size, 0}}, cfg);
    TimePoint t0{};

    // Spreading: two peers get different chunks.
    auto r1 = fetch.pick(1, nullptr, t0);
    auto r2 = fetch.pick(2, nullptr, t0);
    REQUIRE(r1 && r2);
    CHECK(r1->index != r2->index);
    CHECK(!fetch.pick(1, nullptr, t0));  // at its limit
    CHECK(!fetch.pick(3, nullptr, t0));  // everything is out
    CHECK_EQ(fetch.in_flight(), size_t{2});

    // Unsolicited: right header, but peer 3 was never asked.
    std::vector<Hash32> resp;
    REQUIRE(hashes::build_response(*r1, a.layer_nodes(), resp));
    Bytes good = a.payload(resp);
    CHECK(fetch.on_hashes(3, *r1, ByteSpan(good), t0).outcome == PieceLayerFetcher::Outcome::unexpected);
    // Header we never sent (out-of-range index, other root).
    auto bogus = *r1;
    bogus.index = 1u << 20;
    CHECK(fetch.on_hashes(1, bogus, ByteSpan(good), t0).outcome == PieceLayerFetcher::Outcome::unexpected);
    auto other_root = *r1;
    other_root.pieces_root.bytes[0] ^= 1;
    CHECK(fetch.on_hashes(1, other_root, ByteSpan(good), t0).outcome == PieceLayerFetcher::Outcome::unexpected);
    // Wrong length and a bad proof from the asked peer: invalid, nothing stored.
    Bytes cut(good.begin(), good.end() - 32);
    CHECK(fetch.on_hashes(1, *r1, ByteSpan(cut), t0).outcome == PieceLayerFetcher::Outcome::invalid);
    Bytes odd(good.begin(), good.end() - 1);
    CHECK(fetch.on_hashes(1, *r1, ByteSpan(odd), t0).outcome == PieceLayerFetcher::Outcome::invalid);
    Bytes forged = good;
    forged[forged.size() - 5] ^= 0x40;
    auto inv = fetch.on_hashes(1, *r1, ByteSpan(forged), t0);
    CHECK(inv.outcome == PieceLayerFetcher::Outcome::invalid);
    CHECK(!inv.why.empty());
    CHECK_EQ(fetch.hashes_done(), u64{0});
    CHECK_EQ(fetch.invalid_responses(), 3u);
    // The chunk went back to the pool, and peer 1 isn't asked for it again
    // soon (the other chunk is still out with peer 2).
    CHECK_EQ(fetch.in_flight(1), size_t{0});
    CHECK(!fetch.pick(1, nullptr, t0));
    fetch.on_peer_gone(2);  // its chunk is free again
    CHECK_EQ(fetch.in_flight(), size_t{0});
    auto back = fetch.pick(1, nullptr, t0);  // peer 1 can only get the other chunk
    REQUIRE(back);
    CHECK(back->index == r2->index);
    auto r3 = fetch.pick(3, nullptr, t0);
    REQUIRE(r3);
    CHECK(r3->index == r1->index);

    // Reject: the chunk returns to the pool; the rejecting peer is skipped.
    fetch.on_reject(3, *r3, t0);
    CHECK_EQ(fetch.rejects(), 1u);
    CHECK(!fetch.pick(3, nullptr, t0 + std::chrono::seconds(1)));
    auto r4 = fetch.pick(4, nullptr, t0 + std::chrono::seconds(1));
    REQUIRE(r4);
    CHECK(r4->index == r1->index);

    // Timeout: peers 1 and 4 sit on their requests; the chunks go back.
    CHECK(fetch.expire(t0 + std::chrono::seconds(10)).empty());
    auto slow = fetch.expire(t0 + std::chrono::seconds(31));
    CHECK_EQ(slow.size(), size_t{2});
    CHECK_EQ(fetch.in_flight(), size_t{0});
    // A late but correct answer from a peer we asked is still welcome.
    std::vector<Hash32> resp2;
    REQUIRE(hashes::build_response(*r2, a.layer_nodes(), resp2));
    Bytes late = a.payload(resp2);
    CHECK(fetch.on_hashes(2, *r2, ByteSpan(late), t0 + std::chrono::seconds(40)).outcome ==
          PieceLayerFetcher::Outcome::accepted);
    // Duplicate of an already stored chunk: ignored.
    CHECK(fetch.on_hashes(2, *r2, ByteSpan(late), t0 + std::chrono::seconds(41)).outcome ==
          PieceLayerFetcher::Outcome::unexpected);
    // Refusals expire; then the last chunk completes the file.
    TimePoint later = t0 + std::chrono::seconds(200);
    auto r5 = fetch.pick(3, nullptr, later);
    REQUIRE(r5);
    auto res = fetch.on_hashes(3, *r5, ByteSpan(good), later);
    CHECK(res.outcome == PieceLayerFetcher::Outcome::file_complete);
    REQUIRE(res.completed.size() == 1);
    CHECK_EQ(res.completed[0], size_t{0});
    CHECK(fetch.done());
    CHECK(*fetch.layer(0) == a.layer);
}

TEST(hash_fetcher_asks_peers_that_have_the_data) {
    const u32 plen = 4 * merkle::kBlockSize;
    File a(plen, u64{plen} * 1100, 40);  // chunks: pieces 0-511, 512-1023, 1024-1099
    PieceLayerFetcher fetch(plen, {{1, a.root, a.size, 10}});  // the file starts at piece 10
    Bitfield has(10 + 1100);
    has.set(10 + 600);  // only a piece of the second chunk
    TimePoint now{};
    auto r = fetch.pick(7, &has, now);
    REQUIRE(r);
    CHECK_EQ(r->index, 512u);
    CHECK(!fetch.pick(7, &has, now));  // nothing else it has data for
    Bitfield none(10 + 1100);
    CHECK(!fetch.pick(8, &none, now));
    auto relaxed = fetch.pick(8, &none, now, true);  // ... unless nobody better is around
    REQUIRE(relaxed);
    CHECK(relaxed->index != 512u);
    // Identical files share one download.
    PieceLayerFetcher twins(plen, {{0, a.root, a.size, 0}, {2, a.root, a.size, 1100}});
    CHECK_EQ(twins.files_total(), size_t{1});
    while (auto q = twins.pick(1, nullptr, now)) {
        std::vector<Hash32> resp;
        REQUIRE(hashes::build_response(*q, a.layer_nodes(), resp));
        Bytes pl = a.payload(resp);
        auto res = twins.on_hashes(1, *q, ByteSpan(pl), now);
        if (res.outcome == PieceLayerFetcher::Outcome::file_complete) CHECK_EQ(res.completed.size(), size_t{2});
        if (twins.in_flight(1) == 0 && twins.done()) break;
    }
    CHECK(twins.done());
    REQUIRE(twins.layer(2) != nullptr);
    CHECK(*twins.layer(2) == a.layer);
}

TEST(hash_verified_layers_round_trip_through_torrent_file) {
    // A v2 torrent from a magnet (info dict only) gets its layers installed
    // and exported; the exported .torrent parses with layers that verify.
    const u32 plen = 32768;
    std::string data(plen * 3 + 1000, '\0');
    for (size_t i = 0; i < data.size(); ++i) data[i] = static_cast<char>(i * 7 + 3);
    auto blocks = merkle::block_hashes(as_bytes(data));
    auto layer = merkle::piece_layer(blocks, plen);
    Hash32 root = merkle::file_root(blocks);
    BValue leaf = BValue::make_dict();
    leaf.set("length", static_cast<i64>(data.size()));
    leaf.set("pieces root", std::string(root.view()));
    BValue node = BValue::make_dict();
    node.set("", std::move(leaf));
    BValue tree = BValue::make_dict();
    tree.set("big.bin", std::move(node));
    BValue info = BValue::make_dict();
    info.set("file tree", std::move(tree));
    info.set("meta version", 2);
    info.set("name", "big.bin");
    info.set("piece length", static_cast<i64>(plen));
    std::string info_bytes = bencode(info);
    Error err;
    auto ti = TorrentInfo::parse_info_dict(as_bytes(info_bytes), err);
    REQUIRE(ti != nullptr);
    CHECK(!ti->has_all_piece_layers());
    auto wrong = layer;
    wrong.pop_back();
    CHECK(!ti->set_verified_piece_layer(0, wrong));  // the count must match
    CHECK(ti->set_verified_piece_layer(0, layer));
    CHECK(ti->has_all_piece_layers());
    std::string exported = ti->to_torrent_file();
    auto back = TorrentInfo::parse_torrent(as_bytes(exported), err);
    REQUIRE(back != nullptr);
    CHECK(back->info_hashes() == ti->info_hashes());
    CHECK(back->has_all_piece_layers());
    REQUIRE(back->piece_layer(0) != nullptr);
    CHECK(*back->piece_layer(0) == layer);
}

namespace {
SwarmFacts layer_facts() {
    SwarmFacts f;
    f.activity = Activity::downloading;
    f.seconds_active = 40;
    f.session_uptime = 600;
    f.trackers_total = 1;
    f.trackers_working = 1;
    f.dht_nodes = 50;
    f.peers_known = 12;
    f.connect_candidates = 4;
    f.peers_connected = 6;
    f.seeds_connected = 2;
    f.connection_limit = 100;
    f.peers_with_needed = 6;
    f.peers_unchoking_us = 4;
    f.reachability = Reachability::open;
    f.bytes_remaining = 1ull << 30;
    f.fetching_piece_layers = true;
    f.piece_layer_files_total = 4;
    f.piece_layer_files_done = 1;
    f.piece_layer_hashes_total = 1000;
    f.piece_layer_hashes_done = 420;
    f.piece_layer_requests = 3;
    f.v2_peers = 3;
    f.seconds_fetching_piece_layers = 20;
    f.seconds_since_piece_layer_progress = 2;
    return f;
}
const Finding* finding(const Health& h, const char* id) {
    for (const auto& f : h.findings)
        if (f.id == id) return &f;
    return nullptr;
}
}  // namespace

TEST(hash_doctor_shows_piece_layer_progress) {
    SwarmFacts f = layer_facts();
    f.pieces_awaiting_layers = 37;
    Health h = diagnose(f);
    const Finding* fd = finding(h, "fetching-piece-layers");
    REQUIRE(fd != nullptr);
    CHECK(fd->severity == Severity::info);
    CHECK(fd->title.find("42%") != std::string::npos);
    CHECK(fd->detail.find("1 of 4 files") != std::string::npos);
    CHECK(fd->detail.find("37 downloaded pieces") != std::string::npos);
    // Pieces are waiting on it: it's what the headline says.
    CHECK(h.headline == fd->title);
    // Once data flows and nothing waits, it steps back.
    f.pieces_awaiting_layers = 0;
    f.down_rate = 2e6;
    f.down_rate_peak_recent = 2e6;
    f.peers_sending = 4;
    h = diagnose(f);
    REQUIRE(finding(h, "fetching-piece-layers") != nullptr);
    CHECK(h.headline != finding(h, "fetching-piece-layers")->title);
    // Not fetching: no finding.
    f.fetching_piece_layers = false;
    CHECK(finding(diagnose(f), "fetching-piece-layers") == nullptr);
}

TEST(hash_doctor_warns_without_v2_peers_or_answers) {
    SwarmFacts f = layer_facts();
    f.v2_peers = 0;
    f.piece_layer_requests = 0;
    f.seconds_fetching_piece_layers = 90;
    Health h = diagnose(f);
    const Finding* fd = finding(h, "piece-layers-no-v2-peers");
    REQUIRE(fd != nullptr);
    CHECK(fd->severity == Severity::warning);
    CHECK(fd->fix == FixKind::fetch_piece_layers);
    CHECK(h.headline == fd->title);
    // v2 peers, but a minute of rejects and timeouts.
    f = layer_facts();
    f.piece_layer_refusals = 9;
    f.seconds_fetching_piece_layers = 300;
    f.seconds_since_piece_layer_progress = 120;
    h = diagnose(f);
    fd = finding(h, "piece-layers-refused");
    REQUIRE(fd != nullptr);
    CHECK(fd->fix == FixKind::fetch_piece_layers);
    CHECK(fd->detail.find("9 requests") != std::string::npos);
    // Recent progress: just the progress note.
    f.seconds_since_piece_layer_progress = 5;
    h = diagnose(f);
    CHECK(finding(h, "piece-layers-refused") == nullptr);
    CHECK(finding(h, "fetching-piece-layers") != nullptr);
}
