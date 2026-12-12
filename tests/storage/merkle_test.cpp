#include <random>

#include "crypto/sha256.hpp"
#include "storage_test_util.hpp"

using namespace mn;
using namespace mn::storage;

namespace {

// Straight from BEP 52: pad the leaf layer with zero hashes to a power of two,
// then hash pairs upward.
std::vector<std::vector<Hash32>> naive_tree(std::vector<Hash32> leaves) {
    size_t w = 1;
    while (w < leaves.size()) w *= 2;
    leaves.resize(w, Hash32{});
    std::vector<std::vector<Hash32>> layers{leaves};
    while (layers.back().size() > 1) {
        const auto& cur = layers.back();
        std::vector<Hash32> next(cur.size() / 2);
        for (size_t i = 0; i < next.size(); ++i) {
            Bytes buf(64);
            std::memcpy(buf.data(), cur[2 * i].data(), 32);
            std::memcpy(buf.data() + 32, cur[2 * i + 1].data(), 32);
            next[i] = crypto::sha256(buf);
        }
        layers.push_back(std::move(next));
    }
    return layers;
}

std::vector<Hash32> random_hashes(std::mt19937_64& rng, size_t n) {
    std::vector<Hash32> v(n);
    for (auto& h : v)
        for (auto& b : h.bytes) b = static_cast<u8>(rng());
    return v;
}

}  // namespace

TEST(merkle_pad_hashes) {
    CHECK(merkle::pad_hash(0) == Hash32{});
    Bytes zeros(64, 0);
    CHECK(merkle::pad_hash(1) == crypto::sha256(zeros));
    Bytes two(64);
    std::memcpy(two.data(), merkle::pad_hash(1).data(), 32);
    std::memcpy(two.data() + 32, merkle::pad_hash(1).data(), 32);
    CHECK(merkle::pad_hash(2) == crypto::sha256(two));
    CHECK_EQ(merkle::next_pow2(0), u64{1});
    CHECK_EQ(merkle::next_pow2(1), u64{1});
    CHECK_EQ(merkle::next_pow2(5), u64{8});
    CHECK_EQ(merkle::next_pow2(1024), u64{1024});
    CHECK_EQ(merkle::log2_floor(1024), 10u);
}

TEST(merkle_block_hashes_short_last_block) {
    Bytes data(16384 * 2 + 5);
    for (size_t i = 0; i < data.size(); ++i) data[i] = static_cast<u8>(i * 31);
    auto bh = merkle::block_hashes(data);
    REQUIRE(bh.size() == 3);
    CHECK(bh[0] == crypto::sha256(ByteSpan(data).subspan(0, 16384)));
    CHECK(bh[2] == crypto::sha256(ByteSpan(data).subspan(32768, 5)));
    CHECK(merkle::block_hashes({}).empty());
    CHECK(merkle::file_root({}) == Hash32{});
}

TEST(merkle_root_matches_naive_exhaustive) {
    std::mt19937_64 rng(5);
    for (size_t n = 1; n <= 300; ++n) {
        auto leaves = random_hashes(rng, n);
        auto t = naive_tree(leaves);
        CHECK(merkle::file_root(leaves) == t.back()[0]);
        // Wider padding: same as appending zero leaves.
        auto wide = leaves;
        wide.resize(merkle::next_pow2(n) * 2, Hash32{});
        CHECK(merkle::root(leaves, merkle::next_pow2(n) * 2) == naive_tree(wide).back()[0]);
    }
}

TEST(merkle_piece_layers_match_naive) {
    std::mt19937_64 rng(9);
    for (u32 pl : {16384u, 32768u, 65536u, 262144u}) {
        const u64 bpp = pl / 16384;
        for (u64 nblocks = 1; nblocks <= 70; ++nblocks) {
            auto leaves = random_hashes(rng, nblocks);
            const u64 file_size = (nblocks - 1) * 16384 + 1 + rng() % 16384;
            auto t = naive_tree(leaves);
            auto layer = merkle::piece_layer(leaves, pl);
            if (nblocks <= bpp) {
                CHECK(layer.empty());
                CHECK(merkle::piece_root(leaves, file_size, pl) == t.back()[0]);
                CHECK(merkle::root_from_piece_layer({&t.back()[0], 1}, file_size, pl) == t.back()[0]);
                continue;
            }
            const u32 level = merkle::piece_level(pl);
            REQUIRE(layer.size() == (nblocks + bpp - 1) / bpp);
            for (size_t i = 0; i < layer.size(); ++i) {
                CHECK(layer[i] == t[level][i]);
                std::span<const Hash32> piece_blocks(leaves.data() + i * bpp,
                                                     std::min<size_t>(bpp, leaves.size() - i * bpp));
                CHECK(merkle::piece_root(piece_blocks, file_size, pl) == layer[i]);
                CHECK(merkle::verify_piece(piece_blocks, layer[i], file_size, pl));
            }
            CHECK(merkle::root_from_piece_layer(layer, file_size, pl) == t.back()[0]);
            CHECK(merkle::verify_piece_layer(layer, t.back()[0], file_size, pl));
            auto bad = layer;
            bad[bad.size() / 2].bytes[0] ^= 1;
            CHECK(!merkle::verify_piece_layer(bad, t.back()[0], file_size, pl));
            bad.pop_back();
            CHECK(!merkle::verify_piece_layer(bad, t.back()[0], file_size, pl));
        }
    }
}

TEST(merkle_proofs_exhaustive) {
    std::mt19937_64 rng(11);
    for (u64 nblocks : {1ull, 2ull, 3ull, 5ull, 8ull, 13ull, 33ull, 100ull}) {
        auto leaves = random_hashes(rng, nblocks);
        auto naive = naive_tree(leaves);
        auto tree = merkle::MerkleTree::build(leaves, 0, nblocks);
        REQUIRE(!tree.empty());
        CHECK(tree.root() == naive.back()[0]);
        const u32 height = tree.height();
        CHECK_EQ(static_cast<size_t>(height + 1), naive.size());
        for (u32 level = 0; level <= height; ++level)
            for (u64 i = 0; i < tree.width(level); ++i) CHECK(tree.node(level, i) == naive[level][i]);
        for (u32 base = 0; base <= height; ++base) {
            for (u64 len = 1; len <= tree.width(base); len *= 2) {
                for (u64 index = 0; index < tree.width(base); index += len) {
                    std::vector<Hash32> out;
                    const u32 full = height - base - merkle::log2_floor(len);
                    REQUIRE(tree.get_hashes(base, index, len, 64, out));
                    REQUIRE(out.size() == len + full);
                    std::span<const Hash32> hs(out.data(), len), uncles(out.data() + len, full);
                    CHECK(merkle::verify_proof(hs, base, index, uncles, tree.root(), nblocks));
                    // Partial proof reaches a node we can compare against the tree.
                    if (full > 0) {
                        auto pn = merkle::proof_node(hs, base, index, uncles.first(full - 1), nblocks);
                        CHECK(pn.valid);
                        CHECK(pn.hash == tree.node(pn.level, pn.index));
                        CHECK(!merkle::verify_proof(hs, base, index, uncles.first(full - 1), tree.root(), nblocks));
                        auto tampered = out;
                        tampered[len + full - 1].bytes[3] ^= 0x40;
                        CHECK(!merkle::verify_proof({tampered.data(), len}, base, index,
                                                    {tampered.data() + len, full}, tree.root(), nblocks));
                    }
                    auto bad = out;
                    bad[0].bytes[0] ^= 1;
                    CHECK(!merkle::verify_proof({bad.data(), len}, base, index, {bad.data() + len, full}, tree.root(),
                                                nblocks));
                }
            }
        }
        // Malformed requests are refused.
        std::vector<Hash32> out;
        CHECK(!tree.get_hashes(0, 1, 2, 0, out));  // index not a multiple of length
        CHECK(!tree.get_hashes(0, 0, 3, 0, out));  // length not a power of two
        CHECK(!tree.get_hashes(height + 1, 0, 1, 0, out));
        CHECK(!merkle::proof_node({leaves.data(), 1}, 0, tree.width(0), {}, nblocks).valid);
    }
}

TEST(merkle_tree_from_piece_layer) {
    std::mt19937_64 rng(13);
    const u32 pl = 65536;
    const u64 nblocks = 37;
    auto leaves = random_hashes(rng, nblocks);
    auto layer = merkle::piece_layer(leaves, pl);
    auto full = merkle::MerkleTree::build(leaves, 0, nblocks);
    auto upper = merkle::MerkleTree::build(layer, merkle::piece_level(pl), nblocks);
    CHECK(upper.root() == full.root());
    std::vector<Hash32> a, b;
    CHECK(upper.get_hashes(2, 0, 4, 3, a));
    CHECK(full.get_hashes(2, 0, 4, 3, b));
    CHECK(a == b);
    CHECK(!upper.get_hashes(0, 0, 4, 0, a));  // below what this tree stores
}
