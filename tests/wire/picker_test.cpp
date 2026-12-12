#include <algorithm>
#include <chrono>
#include <cstdio>
#include <deque>
#include <map>
#include <set>
#include <vector>

#include "base/random.hpp"
#include "base/test.hpp"
#include "wire/picker.hpp"

using namespace mn;
using namespace mn::wire;

namespace {

constexpr u32 kPiece = 64 * 1024;  // 4 blocks

Picker make(u32 pieces, u32 piece_len = kPiece, u64 total = 0) {
    Picker p;
    p.set_random_first_pieces(0);  // rarest-first from the start unless a test wants otherwise
    p.init(total ? total : u64{pieces} * piece_len, piece_len);
    p.seed_random(12345);
    return p;
}

Bitfield bits(u32 n, std::initializer_list<u32> set) {
    Bitfield b(n);
    for (u32 i : set) b.set(i);
    return b;
}

Bitfield range_bits(u32 n, u32 first, u32 last) {  // [first, last)
    Bitfield b(n);
    for (u32 i = first; i < last; ++i) b.set(i);
    return b;
}

std::set<u32> pieces_of(const std::vector<BlockRef>& v) {
    std::set<u32> s;
    for (auto& b : v) s.insert(b.piece);
    return s;
}

}  // namespace

TEST(picker_geometry) {
    Picker p = make(10, kPiece, u64{10} * kPiece - 1000);
    CHECK_EQ(p.num_pieces(), 10u);
    CHECK_EQ(p.max_blocks_per_piece(), 4u);
    CHECK_EQ(p.piece_size(9), kPiece - 1000);
    CHECK_EQ(p.blocks_in_piece(9), 4u);
    CHECK_EQ(p.block_length({9, 3}), 16384u - 1000u);
    CHECK_EQ(p.block_length({9, 0}), 16384u);
    CHECK_EQ(p.block_length({9, 4}), 0u);
    CHECK_EQ(p.num_wanted_left(), 10u);
    CHECK_EQ(p.wanted_bytes_left(), u64{10} * kPiece - 1000);

    // Pieces smaller than a block.
    Picker small = make(0, 8192, 8192 * 3 + 100);
    CHECK_EQ(small.num_pieces(), 4u);
    CHECK_EQ(small.blocks_in_piece(0), 1u);
    CHECK_EQ(small.block_length({0, 0}), 8192u);
    CHECK_EQ(small.block_length({3, 0}), 100u);

    // Pad bytes shorten a piece.
    p.set_pad_bytes(2, 20000);
    CHECK_EQ(p.piece_size(2), kPiece - 20000);
    CHECK_EQ(p.blocks_in_piece(2), 3u);
    CHECK_EQ(p.block_length({2, 2}), kPiece - 20000 - 32768);
    CHECK_EQ(p.wanted_bytes_left(), u64{10} * kPiece - 1000 - 20000);
    p.set_pad_bytes(2, 0);
    CHECK_EQ(p.piece_size(2), kPiece);
    CHECK_EQ(p.wanted_bytes_left(), u64{10} * kPiece - 1000);

    Picker empty;
    empty.init(0, kPiece);
    std::vector<BlockRef> out;
    CHECK_EQ(empty.pick(1, nullptr, 10, {}, out), size_t{0});
    CHECK_EQ(empty.distributed_copies(), 0.0);
}

TEST(picker_rarest_first_order) {
    const u32 n = 10;
    Picker p = make(n);
    // availability: p0=4, p1=3, p2..4=2, p5..9=1
    Bitfield a = range_bits(n, 0, 10), b = range_bits(n, 0, 5), c = range_bits(n, 0, 2), d = range_bits(n, 0, 1);
    for (auto* bf : {&a, &b, &c, &d}) p.inc_availability(*bf);
    CHECK_EQ(p.availability(0), 4u);
    CHECK_EQ(p.availability(7), 1u);
    std::vector<BlockRef> out;
    std::vector<u32> order;
    for (int i = 0; i < 10; ++i) {
        out.clear();
        CHECK_EQ(p.pick(1, &a, 4, {}, out), size_t{4});
        auto ps = pieces_of(out);
        REQUIRE(ps.size() == 1);  // a whole piece each time
        order.push_back(*ps.begin());
    }
    // pieces with availability 1 first, then 2, then 3, then 4
    for (int i = 0; i < 5; ++i) CHECK(order[i] >= 5);
    for (int i = 5; i < 8; ++i) CHECK(order[i] >= 2 && order[i] <= 4);
    CHECK_EQ(order[8], 1u);
    CHECK_EQ(order[9], 0u);
    std::set<u32> all(order.begin(), order.end());
    CHECK_EQ(all.size(), size_t{10});
    // Nothing left that isn't requested: only end-game duplicates remain, and a
    // peer never gets its own outstanding block twice.
    out.clear();
    CHECK_EQ(p.pick(1, &a, 4, {}, out), size_t{0});
    CHECK(p.in_endgame());
}

TEST(picker_random_tie_break_spreads_peers) {
    // 200 equally rare pieces, 20 seeds asking for one piece each: they should not
    // all land on the same piece.
    Picker p = make(200);
    p.add_seed();
    std::set<u32> first;
    for (PeerId peer = 1; peer <= 20; ++peer) {
        std::vector<BlockRef> out;
        p.pick(peer, nullptr, 4, {}, out);
        REQUIRE(out.size() == 4);
        first.insert(out[0].piece);
    }
    CHECK_EQ(first.size(), size_t{20});  // all distinct (nobody joins another's full piece)
    // Random starting points: a fresh picker with another seed picks differently.
    std::set<u32> starts;
    for (u64 s = 1; s <= 10; ++s) {
        Picker q = make(200);
        q.seed_random(s * 7919);
        q.add_seed();
        std::vector<BlockRef> out;
        q.pick(1, nullptr, 1, {}, out);
        starts.insert(out[0].piece);
    }
    CHECK(starts.size() >= 5);
}

TEST(picker_seed_only_pieces_are_rarest) {
    const u32 n = 6;
    Picker p = make(n);
    p.add_seed();
    Bitfield most = range_bits(n, 0, 5);  // piece 5 only on the seed
    p.inc_availability(most);
    std::vector<BlockRef> out;
    p.pick(1, nullptr, 4, {}, out);
    CHECK(pieces_of(out) == std::set<u32>{5});
    // A bitfield peer can't have it and isn't offered it.
    out.clear();
    p.pick(2, &most, 4, {}, out);
    REQUIRE(out.size() == 4);
    CHECK(out[0].piece < 5);
}

TEST(picker_priorities_and_skip) {
    const u32 n = 10;
    Picker p = make(n);
    Bitfield all = range_bits(n, 0, n);
    Bitfield rare = range_bits(n, 5, 10);
    p.inc_availability(all);
    p.inc_availability(all);
    p.inc_availability(rare);  // 5..9 less... more available actually: 3 vs 2
    // p0..4 availability 2 (rarer), p5..9 availability 3
    for (u32 i = 0; i < 5; ++i) p.set_priority(i, 0);  // skip the rare ones
    p.set_priority(9, 7);                             // most available but highest priority
    CHECK_EQ(p.num_wanted_total(), 5u);
    CHECK_EQ(p.wanted_bytes_left(), u64{5} * kPiece);
    std::vector<BlockRef> out;
    p.pick(1, &all, 4, {}, out);
    CHECK(pieces_of(out) == std::set<u32>{9});
    out.clear();
    for (int i = 0; i < 10; ++i) p.pick(1, &all, 4, {}, out);
    for (auto& b : out) CHECK(b.piece >= 5);  // never a skipped piece
    CHECK_EQ(pieces_of(out).size(), size_t{4});
    CHECK(p.is_interesting(&rare));

    // Bulk priorities: the queue is rebuilt.
    Picker q = make(n);
    q.inc_availability(all);
    std::vector<u8> pr(n, 1);
    pr[3] = 6;
    pr[4] = 0;
    q.set_priorities(pr);
    CHECK_EQ(q.priority(3), 6);
    CHECK_EQ(q.num_wanted_total(), 9u);
    out.clear();
    q.pick(1, &all, 4, {}, out);
    CHECK(pieces_of(out) == std::set<u32>{3});
    out.clear();
    for (int i = 0; i < 12; ++i) q.pick(1, &all, 4, {}, out);
    for (auto& b : out) CHECK(b.piece != 4);
}

TEST(picker_partial_preference_and_speed) {
    const u32 n = 8;
    Picker p = make(n);
    Bitfield all = range_bits(n, 0, n);
    p.inc_availability(all);
    p.inc_availability(all);
    std::vector<BlockRef> a1, a2;
    p.pick(1, &all, 2, {}, a1);
    REQUIRE(a1.size() == 2);
    u32 x = a1[0].piece;
    CHECK_EQ(a1[1].piece, x);
    // Peer 1 continues its own piece.
    p.pick(1, &all, 1, {}, a2);
    REQUIRE(a2.size() == 1);
    CHECK_EQ(a2[0].piece, x);
    CHECK_EQ(a2[0].block, 2u);
    // A fast peer doesn't join a medium peer's piece while new pieces exist.
    PickOptions fast;
    fast.speed = SpeedClass::fast;
    std::vector<BlockRef> f;
    p.pick(2, &all, 1, fast, f);
    REQUIRE(f.size() == 1);
    CHECK(f[0].piece != x);
    // prefer_whole_pieces doesn't join either.
    PickOptions whole;
    whole.prefer_whole_pieces = true;
    std::vector<BlockRef> w;
    p.pick(3, &all, 4, whole, w);
    CHECK(pieces_of(w).count(x) == 0);
    CHECK_EQ(pieces_of(w).size(), size_t{1});
    // A medium peer joins piece x (same speed class) to finish it first.
    std::vector<BlockRef> m;
    p.pick(4, &all, 1, {}, m);
    REQUIRE(m.size() == 1);
    CHECK_EQ(m[0].piece, x);
    CHECK_EQ(m[0].block, 3u);
    CHECK_EQ(p.num_partial(), 3u);
}

TEST(picker_backup_partials_when_nothing_new) {
    // When no new pieces are left, other speed classes' partial pieces are used.
    const u32 n = 1;
    Picker p = make(n);
    p.add_seed();
    std::vector<BlockRef> a, b;
    p.pick(1, nullptr, 2, {}, a);
    PickOptions fast;
    fast.speed = SpeedClass::fast;
    fast.endgame = false;
    p.pick(2, nullptr, 4, fast, b);
    REQUIRE(b.size() == 2);
    CHECK_EQ(b[0].block, 2u);
    CHECK_EQ(b[1].block, 3u);
    CHECK(p.in_endgame());
}

TEST(picker_endgame_bounded_duplicates) {
    const u32 n = 2;
    Picker p = make(n, 32 * 1024);  // 2 blocks per piece
    p.add_seed();
    std::vector<BlockRef> a;
    CHECK_EQ(p.pick(1, nullptr, 10, {}, a), size_t{4});
    CHECK(p.in_endgame());
    // Endgame off: nothing.
    PickOptions no_eg;
    no_eg.endgame = false;
    std::vector<BlockRef> x;
    CHECK_EQ(p.pick(2, nullptr, 10, no_eg, x), size_t{0});
    // Peer 2 gets each block once more.
    std::vector<BlockRef> b;
    CHECK_EQ(p.pick(2, nullptr, 10, {}, b), size_t{4});
    for (auto& r : b) CHECK_EQ(p.block_requests(r), 2u);
    // Bounded at 2 requests per block.
    std::vector<BlockRef> c;
    CHECK_EQ(p.pick(3, nullptr, 10, {}, c), size_t{0});
    // Peer 1 never gets its own block again.
    CHECK_EQ(p.pick(1, nullptr, 10, {}, c), size_t{0});
    // Raising the bound lets a third peer in.
    PickOptions eg3;
    eg3.endgame_max_requests = 3;
    CHECK_EQ(p.pick(3, nullptr, 10, eg3, c), size_t{4});
    CHECK_EQ(p.pick(2, nullptr, 10, eg3, c), size_t{0});  // already has them all

    // Peer 2 delivers block {piece of a[0]}: the others are still outstanding.
    BlockRef blk = a[0];
    CHECK(p.mark_received(blk, 2) == ReceiveResult::accepted);
    CHECK_EQ(p.block_requests(blk), 2u);  // peers 1 and 3
    CHECK(p.mark_received(blk, 1) == ReceiveResult::duplicate);
    CHECK_EQ(p.block_requests(blk), 1u);
    p.abort_request(blk, 3);  // engine cancels the last one
    CHECK_EQ(p.block_requests(blk), 0u);
    CHECK(p.block_peer(blk) == 2u);

    // Primary requester aborts: a duplicate requester is promoted.
    BlockRef blk2 = a[1];
    CHECK_EQ(p.block_requests(blk2), 3u);
    p.abort_request(blk2, 1);
    CHECK_EQ(p.block_requests(blk2), 2u);
    CHECK(p.block_state(blk2) == BlockState::requested);
    p.abort_peer(2);
    p.abort_peer(3);
    CHECK_EQ(p.block_requests(blk2), 0u);
    CHECK(p.block_state(blk2) == BlockState::none);
    CHECK(!p.in_endgame());
    std::vector<BlockRef> d;
    p.pick(9, nullptr, 1, {}, d);
    REQUIRE(d.size() == 1);
    CHECK(d[0] == blk2);
}

TEST(picker_seed_counter_and_availability) {
    const u32 n = 5;
    Picker p = make(n);
    CHECK_EQ(p.unavailable().pieces, n);
    p.add_seed();
    p.add_seed();
    for (u32 i = 0; i < n; ++i) CHECK_EQ(p.availability(i), 2u);
    CHECK_EQ(p.unavailable().pieces, 0u);
    CHECK_EQ(p.unavailable().bytes, u64{0});
    p.remove_seed();
    p.remove_seed();
    p.remove_seed();  // extra removal is ignored
    CHECK_EQ(p.num_seeds(), 0u);
    Bitfield bf = bits(n, {0, 1, 2, 3, 4});
    p.inc_availability(bf);
    CHECK_EQ(p.availability(3), 1u);
    p.peer_became_seed(bf);
    CHECK_EQ(p.availability(3), 1u);
    CHECK_EQ(p.num_seeds(), 1u);
    p.inc_availability(2);
    CHECK_EQ(p.availability(2), 2u);
    p.dec_availability(2);
    p.dec_availability(2);  // underflow guarded
    CHECK_EQ(p.availability(2), 1u);
    p.dec_availability(bf);  // bitfield peer that isn't counted: no underflow
    CHECK_EQ(p.availability(0), 1u);
    // size mismatch is ignored
    p.inc_availability(Bitfield(n + 1, true));
    CHECK_EQ(p.availability(0), 1u);
}

TEST(picker_availability_stride_growth) {
    // More than 8 peers forces the bucket table to grow; order must survive.
    const u32 n = 50;
    Picker p = make(n);
    Bitfield all_but_7(n, true);
    all_but_7.clear(7);
    for (int i = 0; i < 40; ++i) p.inc_availability(all_but_7);
    Bitfield all(n, true);
    p.inc_availability(all);
    CHECK_EQ(p.availability(7), 1u);
    CHECK_EQ(p.availability(8), 41u);
    std::vector<BlockRef> out;
    p.pick(1, &all, 4, {}, out);
    CHECK(pieces_of(out) == std::set<u32>{7});
    for (int i = 0; i < 40; ++i) p.dec_availability(all_but_7);
    CHECK_EQ(p.availability(8), 1u);
    out.clear();
    for (int i = 0; i < 49; ++i) p.pick(1, &all, 4, {}, out);
    CHECK_EQ(pieces_of(out).size(), size_t{49});
}

TEST(picker_hash_failure_reset_reports_peers) {
    const u32 n = 3;
    Picker p = make(n);
    p.add_seed();
    std::vector<BlockRef> a, b;
    p.pick(1, nullptr, 2, {}, a);
    u32 x = a[0].piece;
    p.pick(2, nullptr, 2, {}, b);  // joins piece x (same speed)
    REQUIRE(b.size() == 2);
    CHECK_EQ(b[0].piece, x);
    for (auto& r : a) CHECK(p.mark_received(r, 1) == ReceiveResult::accepted);
    for (auto& r : b) CHECK(p.mark_received(r, 2) == ReceiveResult::accepted);
    CHECK(p.piece_status(x) == PieceStatus::partial);
    CHECK(!p.mark_written(a[0]));
    CHECK(!p.mark_written(a[1]));
    CHECK(!p.mark_written(b[0]));
    CHECK(p.mark_written(b[1]));  // last block -> hashing
    CHECK(p.is_hashing(x));
    CHECK(p.piece_status(x) == PieceStatus::hashing);
    CHECK_EQ(p.stats().hashing, 1u);
    std::vector<PeerId> who;
    p.piece_failed(x, &who);
    std::sort(who.begin(), who.end());
    CHECK(who == (std::vector<PeerId>{1, 2}));
    CHECK(!p.is_partial(x));
    CHECK(p.piece_status(x) == PieceStatus::missing);
    CHECK(p.block_state({x, 0}) == BlockState::none);
    // It is picked again (it's the only one with a seed-only... any order: just present)
    std::vector<BlockRef> again;
    for (int i = 0; i < 3; ++i) p.pick(3, nullptr, 4, {}, again);
    CHECK(pieces_of(again).count(x) == 1);
    // Pass it this time.
    for (auto& r : again)
        if (r.piece == x) {
            p.mark_received(r, 3);
            p.mark_written(r);
        }
    p.piece_passed(x);
    CHECK(p.have(x));
    CHECK_EQ(p.num_have(), 1u);
    CHECK(p.block_state({x, 1}) == BlockState::finished);
    CHECK(p.mark_received({x, 1}, 4) == ReceiveResult::duplicate);
    CHECK(p.mark_received({x, 9}, 4) == ReceiveResult::invalid);
    CHECK(p.mark_received({99, 0}, 4) == ReceiveResult::invalid);
}

TEST(picker_unrequested_and_late_blocks) {
    const u32 n = 2;
    Picker p = make(n);
    p.add_seed();
    // A block that arrives after its request timed out is still accepted.
    std::vector<BlockRef> a;
    p.pick(1, nullptr, 1, {}, a);
    p.abort_request(a[0], 1);
    CHECK(!p.is_partial(a[0].piece));  // empty partial returned to the queue
    CHECK(p.mark_received(a[0], 1) == ReceiveResult::accepted);
    CHECK(p.is_partial(a[0].piece));
    CHECK(p.mark_received(a[0], 2) == ReceiveResult::duplicate);
    // Write failure: block goes back to none and is picked again.
    p.mark_write_failed(a[0]);
    CHECK(p.block_state(a[0]) == BlockState::none);
    std::vector<BlockRef> b;
    p.pick(1, nullptr, 8, {}, b);
    CHECK(std::find(b.begin(), b.end(), a[0]) != b.end());
    // mark_requested bookkeeping
    Picker q = make(1);
    CHECK(q.mark_requested({0, 0}, 5));
    CHECK(!q.mark_requested({0, 0}, 5));  // same peer twice
    CHECK(q.mark_requested({0, 0}, 6));   // explicit duplicate (end-game) allowed
    CHECK_EQ(q.block_requests({0, 0}), 2u);
    CHECK(!q.mark_requested({0, 7}, 5));
    q.abort_request({0, 0}, 7);  // not a requester: ignored
    CHECK_EQ(q.block_requests({0, 0}), 2u);
    q.abort_peer(5);
    q.abort_peer(6);
    CHECK(!q.is_partial(0));
}

TEST(picker_sequential_and_deadlines) {
    const u32 n = 20;
    Picker p = make(n);
    Bitfield all(n, true);
    p.inc_availability(all);
    p.set_have(0);
    p.set_have(2);
    p.set_priority(3, 0);
    PickOptions seq;
    seq.sequential = true;
    std::vector<BlockRef> out;
    p.pick(1, &all, 12, seq, out);
    std::vector<u32> got;
    for (auto& b : out)
        if (got.empty() || got.back() != b.piece) got.push_back(b.piece);
    CHECK(got == (std::vector<u32>{1, 4, 5}));
    // Deadlines override everything, in the given order.
    Picker d = make(n);
    d.inc_availability(all);
    Bitfield rare = bits(n, {15});
    d.inc_availability(rare);  // 15 is now *more* available; rarest would be anything else
    PieceRange ranges[] = {{15, 16}, {6, 8}};
    PickOptions dl;
    dl.deadlines = ranges;
    std::vector<BlockRef> o2;
    d.pick(1, &all, 10, dl, o2);
    REQUIRE(o2.size() == 10);
    CHECK_EQ(o2[0].piece, 15u);
    CHECK_EQ(o2[3].piece, 15u);
    CHECK_EQ(o2[4].piece, 6u);
    CHECK_EQ(o2[8].piece, 7u);
    // Deadline pieces already partial get their remaining blocks.
    std::vector<BlockRef> o3;
    d.pick(2, &all, 2, dl, o3);
    REQUIRE(o3.size() == 2);
    CHECK_EQ(o3[0].piece, 7u);
    CHECK_EQ(o3[0].block, 2u);
}

TEST(picker_allowed_fast_when_choked) {
    const u32 n = 10;
    Picker p = make(n);
    Bitfield has = bits(n, {1, 2, 3});
    p.inc_availability(has);
    u32 af[] = {2, 7, 99};
    PickOptions o;
    o.choked = true;
    o.allowed_fast = af;
    std::vector<BlockRef> out;
    p.pick(1, &has, 10, o, out);
    CHECK_EQ(out.size(), size_t{4});
    CHECK(pieces_of(out) == std::set<u32>{2});
    PickOptions none;
    none.choked = true;
    out.clear();
    CHECK_EQ(p.pick(1, &has, 10, none, out), size_t{0});
    // Suggested pieces are preferred over rarest-first.
    Picker q = make(n);
    Bitfield all(n, true);
    q.inc_availability(all);
    q.inc_availability(bits(n, {8}));
    u32 sug[] = {8};
    PickOptions so;
    so.suggested = sug;
    out.clear();
    q.pick(1, &all, 4, so, out);
    CHECK(pieces_of(out) == std::set<u32>{8});
}

TEST(picker_random_first_pieces) {
    // With fewer than 4 pieces, picks are random rather than strictly rarest.
    std::set<u32> firsts;
    for (u64 s = 1; s <= 30; ++s) {
        Picker p;
        p.init(u64{100} * kPiece, kPiece);
        p.seed_random(s * 104729);
        Bitfield all(100, true);
        p.inc_availability(all);
        p.inc_availability(range_bits(100, 1, 100));  // piece 0 is the rarest
        std::vector<BlockRef> out;
        p.pick(1, &all, 4, {}, out);
        firsts.insert(out[0].piece);
    }
    CHECK(firsts.size() > 10);
    // Once we have 4 pieces, rarest-first applies.
    Picker p;
    p.init(u64{100} * kPiece, kPiece);
    Bitfield all(100, true);
    p.inc_availability(all);
    p.inc_availability(range_bits(100, 1, 100));
    for (u32 i = 50; i < 54; ++i) p.set_have(i);
    std::vector<BlockRef> out;
    p.pick(1, &all, 4, {}, out);
    CHECK(pieces_of(out) == std::set<u32>{0});
}

TEST(picker_unavailable_math) {
    const u32 n = 10;
    const u64 total = u64{n} * kPiece - 1000;
    Picker p = make(n, kPiece, total);
    Bitfield first5 = range_bits(n, 0, 5);
    p.inc_availability(first5);
    UnavailableInfo u = p.unavailable();
    CHECK_EQ(u.pieces, 5u);
    CHECK_EQ(u.bytes, u64{4} * kPiece + (kPiece - 1000));
    p.set_priority(6, 0);  // not wanted -> not counted
    u = p.unavailable();
    CHECK_EQ(u.pieces, 4u);
    CHECK_EQ(u.bytes, u64{3} * kPiece + (kPiece - 1000));
    // A peer delivered one block of piece 5 and left: 3 blocks still missing.
    Bitfield has5 = bits(n, {5});
    p.inc_availability(has5);
    CHECK(p.mark_received({5, 0}, 7) == ReceiveResult::accepted);
    p.dec_availability(has5);
    u = p.unavailable();
    CHECK_EQ(u.pieces, 4u);
    CHECK_EQ(u.bytes, u64{3} * kPiece + (kPiece - 1000) - 16384);
    CHECK(p.piece_status(5) == PieceStatus::partial);
    CHECK(p.piece_status(7) == PieceStatus::unavailable);
    CHECK(p.piece_status(6) == PieceStatus::skipped);
    CHECK(p.piece_status(0) == PieceStatus::missing);
    p.set_have(0);
    CHECK(p.piece_status(0) == PieceStatus::have);
    PickerStats s = p.stats();
    CHECK_EQ(s.unavailable_pieces, 4u);
    CHECK_EQ(s.wanted_total, 9u);
    CHECK_EQ(s.wanted_left, 8u);
    CHECK_EQ(s.have, 1u);
    CHECK_EQ(s.min_wanted_availability, 0u);
    CHECK_EQ(s.wanted_bytes_left, total - kPiece - kPiece);
    // "28% of what's left isn't available"
    double frac = static_cast<double>(s.unavailable_bytes) / static_cast<double>(s.wanted_bytes_left);
    CHECK(frac > 0.4 && frac < 0.5);
    std::vector<PieceStatus> map;
    p.piece_map(map);
    CHECK_EQ(map.size(), size_t{n});
    CHECK(map[0] == PieceStatus::have);
    CHECK(map[9] == PieceStatus::unavailable);
    // A seed makes everything available.
    p.add_seed();
    CHECK_EQ(p.unavailable().pieces, 0u);
    CHECK_EQ(p.stats().min_wanted_availability, 1u);
}

TEST(picker_distributed_copies_and_interest) {
    const u32 n = 4;
    Picker p = make(n);
    // avail [2,1,1,3], we have piece 1 -> counting ourselves [2,2,1,3]
    p.inc_availability(bits(n, {0, 1, 2, 3}));
    p.inc_availability(bits(n, {0, 3}));
    p.inc_availability(bits(n, {3}));
    p.set_have(1);
    CHECK(p.distributed_copies() == 1.75);
    p.add_seed();
    CHECK(p.distributed_copies() == 2.75);

    Bitfield only1 = bits(n, {1});
    Bitfield has2 = bits(n, {2});
    CHECK(!p.is_interesting(&only1));
    CHECK(p.is_interesting(&has2));
    CHECK(p.is_interesting(nullptr));
    p.set_priority(2, 0);
    CHECK(!p.is_interesting(&has2));
    CHECK(!p.is_interesting(2u));
    CHECK(p.is_interesting(0u));
    // Larger bitfields exercise the 8-byte path.
    Picker q = make(1000);
    for (u32 i = 0; i < 1000; ++i)
        if (i != 777) q.set_have(i);
    Bitfield has777 = bits(1000, {777});
    Bitfield has5 = bits(1000, {5});
    CHECK(q.is_interesting(&has777));
    CHECK(!q.is_interesting(&has5));
    q.set_have(777);
    CHECK(q.is_seed());
    CHECK(!q.is_interesting(nullptr));
    std::vector<BlockRef> out;
    CHECK_EQ(q.pick(1, nullptr, 4, {}, out), size_t{0});
    // Clearing have (recheck) brings the piece back.
    q.set_have(777, false);
    CHECK_EQ(q.pick(1, nullptr, 4, {}, out), size_t{4});
    CHECK_EQ(out[0].piece, 777u);
}

TEST(picker_sparse_peer_fallback) {
    // A peer with a handful of the *most* common pieces: rarest-first buckets are
    // full of pieces it lacks; the bitfield scan finds its pieces anyway.
    const u32 n = 20000;
    Picker p = make(n, 16384);
    Bitfield common(n);
    for (u32 i = 0; i < 10; ++i) common.set(i * 1999);
    for (int k = 0; k < 5; ++k) p.inc_availability(common);
    Bitfield others(n, true);
    p.inc_availability(others);
    // Rarest among its pieces: make piece 3*1999 rarer than its other ones.
    Bitfield one = bits(n, {3 * 1999});
    for (int k = 0; k < 5; ++k) p.dec_availability(one);
    std::vector<BlockRef> out;
    p.pick(2, &common, 1, {}, out);
    REQUIRE(out.size() == 1);
    CHECK_EQ(out[0].piece, 3u * 1999u);
    out.clear();
    p.pick(1, &common, 3, {}, out);
    REQUIRE(out.size() == 3);
    for (auto& b : out) CHECK(b.piece % 1999 == 0 && b.piece != 3 * 1999);
}

TEST(picker_bulk_availability_dirty_paths) {
    // Large bitfields update counters only; diagnostics stay exact before the
    // lazy rebuild, and picks see the new order afterwards.
    const u32 n = 1000;
    Picker p = make(n);
    Bitfield half = range_bits(n, 0, 500);
    p.inc_availability(half);
    CHECK_EQ(p.unavailable().pieces, 500u);  // computed while the buckets are stale
    CHECK(!p.in_endgame());
    CHECK_EQ(p.stats().min_wanted_availability, 0u);
    std::vector<BlockRef> out;
    p.pick(1, &half, 4, {}, out);
    REQUIRE(out.size() == 4);
    CHECK(out[0].piece < 500);
    CHECK_EQ(p.unavailable().pieces, 500u);  // after the rebuild
    for (int i = 0; i < 20; ++i) p.inc_availability(half);  // forces a wider stride
    Bitfield all(n, true);
    p.inc_availability(all);
    CHECK_EQ(p.availability(0), 22u);
    CHECK_EQ(p.availability(999), 1u);
    out.clear();
    p.pick(2, &all, 4, {}, out);
    REQUIRE(out.size() == 4);
    CHECK(out[0].piece >= 500);
    for (int i = 0; i < 21; ++i) p.dec_availability(half);
    CHECK_EQ(p.availability(0), 1u);
    CHECK_EQ(p.stats().min_wanted_availability, 1u);
    out.clear();
    for (int i = 0; i < 300; ++i) p.pick(3, &all, 4, {}, out);
    CHECK_EQ(pieces_of(out).size(), size_t{300});
    p.dec_availability(all);
    CHECK_EQ(p.unavailable().pieces, n);  // queued and requested-but-not-received pieces alike
}

// ---- randomized simulation --------------------------------------------------------

namespace {

struct SimPeer {
    PeerId id = 0;
    bool connected = false;
    bool seed = false;
    bool permanent = false;
    Bitfield has;
    SpeedClass speed = SpeedClass::medium;
    u32 limit = 8;
    bool choked = false;
    std::vector<u32> allowed_fast;
    std::vector<BlockRef> outstanding;
};

struct BlockKey {
    u32 piece, block;
    bool operator<(const BlockKey& o) const { return piece != o.piece ? piece < o.piece : block < o.block; }
};

void simulate(u64 seed, u32 n, u32 num_peers) {
    const u64 total = u64{n} * kPiece - 5000;
    Picker pk;
    pk.init(total, kPiece);
    pk.seed_random(seed);
    // A deterministic local RNG for the simulation itself.
    u64 rs = seed * 0x9E3779B97F4A7C15ull + 1;
    auto rnd = [&]() {
        rs ^= rs << 13;
        rs ^= rs >> 7;
        rs ^= rs << 17;
        return rs;
    };
    auto chance = [&](double p) { return static_cast<double>(rnd() % 1000000) < p * 1000000.0; };

    std::vector<u8> prio(n, 4);
    for (u32 i = 0; i < n; ++i) {
        u64 r = rnd() % 20;
        prio[i] = r == 0 ? 0 : r == 1 ? 7 : r == 2 ? 1 : 4;
    }
    pk.set_priorities(prio);
    u32 wanted = 0;
    for (u8 x : prio) wanted += x > 0;
    CHECK_EQ(pk.num_wanted_left(), wanted);

    PeerId next_id = 1;
    std::vector<SimPeer> peers(num_peers);
    for (u32 i = 0; i < num_peers; ++i) {
        SimPeer& sp = peers[i];
        sp.seed = i < 2;
        sp.permanent = i == 0;
        sp.has = Bitfield(n);
        double density = 0.1 + static_cast<double>(rnd() % 90) / 100.0;
        for (u32 k = 0; k < n; ++k)
            if (sp.seed || chance(density)) sp.has.set(k);
        sp.speed = static_cast<SpeedClass>(rnd() % 3);
        sp.limit = 2 + static_cast<u32>(rnd() % 14);
        for (int k = 0; k < 3; ++k) sp.allowed_fast.push_back(static_cast<u32>(rnd() % n));
    }
    std::map<BlockKey, std::set<PeerId>> req;  // outstanding requests per block

    auto connect = [&](SimPeer& sp) {
        sp.id = next_id++;
        sp.connected = true;
        sp.choked = false;
        if (sp.seed) pk.add_seed();
        else pk.inc_availability(sp.has);
    };
    auto drop_request = [&](SimPeer& sp, size_t idx, bool tell_picker) {
        BlockRef b = sp.outstanding[idx];
        auto it = req.find({b.piece, b.block});
        if (it != req.end()) {
            it->second.erase(sp.id);
            if (it->second.empty()) req.erase(it);
        }
        if (tell_picker) pk.abort_request(b, sp.id);
        sp.outstanding[idx] = sp.outstanding.back();
        sp.outstanding.pop_back();
    };
    auto disconnect = [&](SimPeer& sp) {
        while (!sp.outstanding.empty()) drop_request(sp, sp.outstanding.size() - 1, false);
        pk.abort_peer(sp.id);
        if (sp.seed) pk.remove_seed();
        else pk.dec_availability(sp.has);
        sp.connected = false;
    };
    // Engine-like cancel of every other request for a block (end-game).
    auto cancel_others = [&](BlockRef b, PeerId except) {
        for (SimPeer& o : peers) {
            if (!o.connected || o.id == except) continue;
            for (size_t k = 0; k < o.outstanding.size(); ++k) {
                if (o.outstanding[k] == b) {
                    drop_request(o, k, true);
                    break;
                }
            }
        }
    };
    auto cancel_piece = [&](u32 piece) {
        for (SimPeer& o : peers) {
            if (!o.connected) continue;
            for (size_t k = o.outstanding.size(); k-- > 0;)
                if (o.outstanding[k].piece == piece) drop_request(o, k, true);
        }
    };

    for (SimPeer& sp : peers) connect(sp);
    int hash_failures = 0, endgame_dups = 0;
    std::vector<BlockRef> out;
    int step = 0;
    for (; step < 200000 && pk.num_wanted_left() > 0; ++step) {
        SimPeer& sp = peers[rnd() % num_peers];
        if (!sp.connected) {
            if (chance(0.05)) connect(sp);
            continue;
        }
        if (!sp.permanent && chance(0.005)) {
            disconnect(sp);
            continue;
        }
        if (chance(0.02)) {
            sp.choked = !sp.choked;
            if (sp.choked) {  // choke: every request not in the allowed-fast set is dropped
                for (size_t k = sp.outstanding.size(); k-- > 0;) {
                    u32 pc = sp.outstanding[k].piece;
                    if (std::find(sp.allowed_fast.begin(), sp.allowed_fast.end(), pc) == sp.allowed_fast.end())
                        drop_request(sp, k, true);
                }
            }
        }
        // Deliver / reject some outstanding requests.
        for (size_t k = sp.outstanding.size(); k-- > 0;) {
            if (chance(0.02)) {
                drop_request(sp, k, true);  // reject / timeout
                continue;
            }
            if (!chance(0.4)) continue;
            BlockRef b = sp.outstanding[k];
            drop_request(sp, k, false);
            ReceiveResult rr = pk.mark_received(b, sp.id);
            if (rr != ReceiveResult::accepted) continue;
            cancel_others(b, sp.id);
            if (pk.mark_written(b)) {
                if (chance(0.03)) {
                    std::vector<PeerId> who;
                    pk.piece_failed(b.piece, &who);
                    CHECK(!who.empty());
                    ++hash_failures;
                } else {
                    pk.piece_passed(b.piece);
                    cancel_piece(b.piece);
                }
            }
        }
        // Pick more.
        if (sp.outstanding.size() < sp.limit) {
            PickOptions o;
            o.speed = sp.speed;
            o.choked = sp.choked;
            o.allowed_fast = sp.allowed_fast;
            o.sequential = (step / 5000) % 4 == 3;
            o.prefer_whole_pieces = sp.speed == SpeedClass::fast && (step & 1);
            u32 dl[2] = {static_cast<u32>(rnd() % n), 0};
            dl[1] = std::min(n, dl[0] + 2);
            PieceRange range[1] = {{dl[0], dl[1]}};
            if (step % 7 == 0) o.deadlines = range;
            out.clear();
            pk.pick(sp.id, sp.seed ? nullptr : &sp.has, sp.limit - static_cast<u32>(sp.outstanding.size()), o, out);
            for (BlockRef b : out) {
                CHECK(sp.seed || sp.has.get(b.piece));
                CHECK(pk.priority(b.piece) > 0);
                CHECK(!pk.have(b.piece));
                if (sp.choked)
                    CHECK(std::find(sp.allowed_fast.begin(), sp.allowed_fast.end(), b.piece) != sp.allowed_fast.end());
                auto& holders = req[{b.piece, b.block}];
                CHECK(holders.count(sp.id) == 0);  // never twice to the same peer
                if (!holders.empty()) {
                    // A block outstanding elsewhere: only allowed in end-game, bounded.
                    CHECK(pk.in_endgame());
                    CHECK(holders.size() < 2);
                    ++endgame_dups;
                }
                holders.insert(sp.id);
                sp.outstanding.push_back(b);
            }
        }
        // Periodic deep consistency check against the picker's own bookkeeping.
        if (step % 37 == 0) {
            for (const auto& [k, holders] : req) {
                BlockRef b{k.piece, k.block};
                BlockState st = pk.block_state(b);
                CHECK(st == BlockState::requested);
                CHECK_EQ(pk.block_requests(b), static_cast<u32>(holders.size()));
            }
            PickerStats s = pk.stats();
            CHECK_EQ(s.wanted_left, pk.num_wanted_left());
        }
    }
    CHECK_EQ(pk.num_wanted_left(), 0u);
    for (u32 i = 0; i < n; ++i) CHECK_EQ(pk.have(i), prio[i] > 0);
    CHECK_EQ(pk.wanted_bytes_left(), u64{0});
    std::printf("    simulation seed %llu: %d steps, %d hash failures, %d end-game duplicates\n",
                static_cast<unsigned long long>(seed), step, hash_failures, endgame_dups);
}

}  // namespace

TEST(picker_randomized_simulation) {
    simulate(1, 300, 25);
    simulate(2, 120, 8);
    simulate(3, 500, 40);
}

// ---- benchmark -----------------------------------------------------------------------

TEST(picker_benchmark_100k) {
    using clk = std::chrono::steady_clock;
    const u32 n = 100000;
    const u32 plen = 256 * 1024;  // 16 blocks per piece
    Picker pk;
    pk.init(u64{n} * plen, plen);
    pk.seed_random(42);
    for (u32 i = 0; i < n; i += 10) pk.set_have(i);  // 10% done (resume)

    u64 rs = 0x1234567;
    auto rnd = [&]() {
        rs ^= rs << 13;
        rs ^= rs >> 7;
        rs ^= rs << 17;
        return rs;
    };
    const u32 num_bitfield_peers = 150, num_seeds = 50;
    std::vector<Bitfield> peers;
    peers.reserve(num_bitfield_peers);
    for (u32 i = 0; i < num_bitfield_peers; ++i) {
        Bitfield b(n);
        u64 density = 5 + rnd() % 90;
        for (u32 k = 0; k < n; ++k)
            if (rnd() % 100 < density) b.set(k);
        peers.push_back(std::move(b));
    }
    auto t0 = clk::now();
    for (auto& b : peers) pk.inc_availability(b);
    for (u32 i = 0; i < num_seeds; ++i) pk.add_seed();
    auto t1 = clk::now();
    double join_us = std::chrono::duration<double, std::micro>(t1 - t0).count() / num_bitfield_peers;

    // Keep ~400 pieces in flight (a realistic number of partial pieces): complete
    // the oldest piece whenever there are more.
    std::deque<std::vector<BlockRef>> inflight;
    std::vector<BlockRef> out;
    out.reserve(64);
    auto retire = [&]() {
        while (inflight.size() > 400) {
            auto& v = inflight.front();
            PeerId who = 1;
            for (auto& b : v) {
                pk.mark_received(b, who);
                pk.mark_written(b);
            }
            for (auto& b : v)
                if (!pk.have(b.piece) && pk.is_hashing(b.piece)) pk.piece_passed(b.piece);
            inflight.pop_front();
        }
    };
    auto bench = [&](const char* label, int iters, auto&& one_pick) {
        double total_us = 0;
        size_t blocks = 0;
        for (int i = 0; i < iters; ++i) {
            out.clear();
            auto a = clk::now();
            blocks += one_pick(i);
            auto b = clk::now();
            total_us += std::chrono::duration<double, std::micro>(b - a).count();
            inflight.push_back(out);
            retire();
        }
        std::printf("    %-44s %8.2f us/pick (%zu blocks, %d picks)\n", label, total_us / iters, blocks, iters);
    };
    PickOptions o;
    bench("seed peer, 16 blocks (rarest-first)", 5000,
          [&](int i) { return pk.pick(1000 + static_cast<PeerId>(i % 50), nullptr, 16, o, out); });
    bench("bitfield peers (5-95% of pieces), 16 blocks", 5000,
          [&](int i) { return pk.pick(static_cast<PeerId>(i % 150), &peers[i % 150], 16, o, out); });
    bench("bitfield peers, 4 blocks", 5000,
          [&](int i) { return pk.pick(static_cast<PeerId>(i % 150), &peers[i % 150], 4, o, out); });
    Bitfield sparse(n);
    for (int k = 0; k < 40; ++k) sparse.set(static_cast<u32>(rnd() % n));
    bench("sparse peer (40 pieces), 16 blocks", 500, [&](int) { return pk.pick(5000, &sparse, 16, o, out); });
    PickOptions seq;
    seq.sequential = true;
    bench("sequential, bitfield peers, 16 blocks", 2000,
          [&](int i) { return pk.pick(static_cast<PeerId>(i % 150), &peers[i % 150], 16, seq, out); });
    std::printf("    peer join (inc_availability, 100k-piece bitfield): %.1f us/peer\n", join_us);
    auto t2 = clk::now();
    PickerStats s = pk.stats();
    auto t3 = clk::now();
    std::printf("    stats(): %.1f us (have %u, partial %u, distributed copies %.3f)\n",
                std::chrono::duration<double, std::micro>(t3 - t2).count(), s.have, s.partial, s.distributed_copies);
    CHECK(s.partial < 2000);
}
