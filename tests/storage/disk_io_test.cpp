#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <random>
#include <thread>

#include "storage/file_io.hpp"
#include "storage/merkle.hpp"
#include "storage_test_util.hpp"

#ifdef _WIN32
#include <windows.h>

#include "base/encoding.hpp"
#else
#include <sys/stat.h>
#include <unistd.h>
#endif

using namespace mn;
using namespace mn::storage;
using namespace mn::storage::test_util;

namespace {

DiskIoConfig small_config() {
    DiskIoConfig c;
    c.threads = 4;
    return c;
}

// A layout exercising the awkward cases: tiny files spanning pieces, empty
// files, a nested directory, a last short piece.
Torrent awkward_torrent(u64 seed) {
    return make_torrent(32768,
                        {fe("t/a.bin", 1000), fe("t/empty.txt", 0), fe("t/sub/b.bin", 70000), fe("t/c.bin", 5),
                         fe("t/sub/deeper/d.bin", 100000), fe("t/z/empty2", 0), fe("t/e.bin", 12345)},
                        seed);
}

void verify_files(const Torrent& t, const std::string& root) {
    for (size_t i = 0; i < t.layout->num_files(); ++i) {
        const FileEntry& f = t.layout->file(i);
        if (f.pad || f.size == 0) continue;
        CHECK(file_equals(fs::join(root, f.path), t.file_data(i)));
    }
}

void corrupt_byte(const std::string& path, u64 offset) {
    std::fstream f(fs::to_path(path), std::ios::in | std::ios::out | std::ios::binary);
    REQUIRE(f.good());
    f.seekg(static_cast<std::streamoff>(offset));
    char c = 0;
    f.read(&c, 1);
    c = static_cast<char>(c ^ 0x5A);
    f.seekp(static_cast<std::streamoff>(offset));
    f.write(&c, 1);
    REQUIRE(f.good());
}

void set_read_only(const std::string& path, bool ro) {
    std::error_code ec;
    auto p = fs::to_path(path);
    if (ro)
        std::filesystem::permissions(p,
                                     std::filesystem::perms::owner_write | std::filesystem::perms::group_write |
                                         std::filesystem::perms::others_write,
                                     std::filesystem::perm_options::remove, ec);
    else
        std::filesystem::permissions(p, std::filesystem::perms::owner_write, std::filesystem::perm_options::add, ec);
}

bool running_as_root() {
#ifdef _WIN32
    return false;
#else
    return ::geteuid() == 0;
#endif
}

}  // namespace

TEST(disk_write_hash_read_roundtrip) {
    TempDir dir("roundtrip");
    Loop loop;
    Torrent t = awkward_torrent(1);
    DiskIo io(small_config(), loop.poster());
    Error err;
    StorageId id = io.add_storage(params(t, dir.path), &err);
    REQUIRE(id != kInvalidStorage);
    CHECK(!write_all(loop, io, id, t));
    for (u32 p = 0; p < t.layout->num_pieces(); ++p) {
        HashResult h = hash_piece(loop, io, id, p);
        CHECK(!h.error);
        CHECK(h.v1 == t.piece_hash(p));
        CHECK(h.v2.empty());
    }
    std::mt19937_64 rng(3);
    for (int i = 0; i < 200; ++i) {
        u32 p = static_cast<u32>(rng() % t.layout->num_pieces());
        u32 ps = t.layout->piece_size(p);
        u32 off = static_cast<u32>(rng() % ps);
        u32 len = 1 + static_cast<u32>(rng() % (ps - off));
        auto [e, data] = read(loop, io, id, p, off, len);
        CHECK(!e);
        CHECK(data.size() == len && std::memcmp(data.data(), t.piece(p).data() + off, len) == 0);
    }
    // Everything is on disk with the right contents; empty files appear after a check.
    verify_files(t, dir.path);
    CHECK(!fs::exists(dir.sub("t/empty.txt")));
    auto [ce, have] = check(loop, io, id, t);
    CHECK(!ce);
    CHECK(have.all());
    CHECK(fs::exists(dir.sub("t/empty.txt")));
    CHECK(fs::exists(dir.sub("t/z/empty2")));
    DiskStats s = io.stats();
    CHECK(s.total_written >= t.layout->total_size());
    CHECK(s.write_cache_dirty_bytes == 0);
}

TEST(disk_hash_reads_back_from_disk) {
    TempDir dir("readback");
    Loop loop;
    Torrent t = awkward_torrent(2);
    {
        DiskIo io(small_config(), loop.poster());
        StorageId id = io.add_storage(params(t, dir.path));
        CHECK(!write_all(loop, io, id, t));
        CHECK(!wait_handler(loop, [&](DiskIo::Handler h) { io.release_files(id, h); }));
    }
    // A fresh instance has nothing cached: hashing must read the files back.
    DiskIo io(small_config(), loop.poster());
    StorageId id = io.add_storage(params(t, dir.path));
    const u64 before = io.stats().total_read;
    for (u32 p = 0; p < t.layout->num_pieces(); ++p) {
        HashResult h = hash_piece(loop, io, id, p);
        CHECK(!h.error);
        CHECK(h.v1 == t.piece_hash(p));
    }
    CHECK(io.stats().total_read - before >= t.layout->total_size());
    // A piece whose file is missing hashes to something else, without an error.
    TempDir empty("readback-empty");
    StorageId id2 = io.add_storage(params(t, empty.path));
    HashResult h = hash_piece(loop, io, id2, 0);
    CHECK(!h.error);
    CHECK(h.v1 != t.piece_hash(0));
}

TEST(disk_partial_piece_mixed_cache_and_disk) {
    // The middle of a piece was written by an earlier session (on disk only);
    // the rest arrives now (cache only): hashing combines both.
    TempDir dir("mixed");
    Loop loop;
    Torrent t = make_torrent(262144, {fe("big.bin", 262144 * 3)}, 4);
    auto blocks = blocks_of(*t.layout, {1});
    std::vector<BlockRef> first(blocks.begin() + 3, blocks.begin() + 9), second;
    for (size_t i = 0; i < blocks.size(); ++i)
        if (i < 3 || i >= 9) second.push_back(blocks[i]);
    {
        DiskIo io(small_config(), loop.poster());
        StorageId id = io.add_storage(params(t, dir.path));
        CHECK(!write_blocks(loop, io, id, t, first));
    }
    DiskIoConfig cfg = small_config();
    cfg.idle_flush_after = Millis(600000);
    DiskIo io(cfg, loop.poster());
    StorageId id = io.add_storage(params(t, dir.path));
    size_t done = 0;
    for (const auto& b : second) {
        const u8* src = t.data.data() + t.layout->piece_offset(1) + b.offset;
        io.async_write(id, 1, b.offset, Bytes(src, src + b.len), [&](Error e) {
            CHECK(!e);
            ++done;
        });
    }
    HashResult h = hash_piece(loop, io, id, 1);  // also writes the cached blocks out
    CHECK(!h.error);
    CHECK(h.v1 == t.piece_hash(1));
    CHECK(loop.run_until([&] { return done == second.size(); }));
    CHECK(io.stats().write_cache_dirty_bytes == 0);
}

TEST(disk_overwrite_resets_hash) {
    TempDir dir("overwrite");
    Loop loop;
    Torrent t = make_torrent(65536, {fe("f.bin", 65536 * 2)}, 5);
    DiskIo io(small_config(), loop.poster());
    StorageId id = io.add_storage(params(t, dir.path));
    // Write piece 0 with one corrupted block: hash must fail.
    auto blocks = blocks_of(*t.layout, {0});
    size_t done = 0;
    for (const auto& b : blocks) {
        Bytes data(t.piece(0).begin() + b.offset, t.piece(0).begin() + b.offset + b.len);
        if (b.offset == 16384) data[100] ^= 1;
        io.async_write(id, 0, b.offset, std::move(data), [&](Error) { ++done; });
    }
    loop.run_until([&] { return done == blocks.size(); });
    HashResult bad = hash_piece(loop, io, id, 0);
    CHECK(!bad.error);
    CHECK(bad.v1 != t.piece_hash(0));
    // Re-download just the bad block: the piece now verifies (re-reading the rest).
    CHECK(!write_blocks(loop, io, id, t, {BlockRef{0, 16384, 16384}}));
    HashResult good = hash_piece(loop, io, id, 0);
    CHECK(!good.error);
    CHECK(good.v1 == t.piece_hash(0));
    // Overwrite while still cached and before hashing; duplicate writes are fine.
    CHECK(!write_blocks(loop, io, id, t, blocks_of(*t.layout, {1})));
    CHECK(!write_blocks(loop, io, id, t, {BlockRef{1, 0, 16384}, BlockRef{1, 0, 16384}}));
    // Unaligned overlapping writes.
    CHECK(!write_blocks(loop, io, id, t, {BlockRef{1, 1000, 20000}, BlockRef{1, 500, 100}, BlockRef{1, 30000, 35536}}));
    HashResult h1 = hash_piece(loop, io, id, 1);
    CHECK(!h1.error);
    CHECK(h1.v1 == t.piece_hash(1));
    verify_files(t, dir.path);
}

TEST(disk_read_cache_coherent_after_overwrite) {
    // A seeding read while a newer block is only in the write cache reads the
    // old bytes from disk for the read-ahead chunk. Once that block is written
    // and leaves the cache, reads must not see the old bytes again.
    TempDir dir("rcache");
    Loop loop;
    Torrent t = make_torrent(262144, {fe("f.bin", 262144)}, 14);
    DiskIoConfig cfg = small_config();
    cfg.idle_flush_after = Millis(600000);
    DiskIo io(cfg, loop.poster());
    StorageId id = io.add_storage(params(t, dir.path));
    CHECK(!write_all(loop, io, id, t));
    CHECK(hash_piece(loop, io, id, 0).v1 == t.piece_hash(0));
    Bytes fresh(16384, 0xAB);
    bool wrote = false;
    io.async_write(id, 0, 32768, fresh, [&](Error e) {
        CHECK(!e);
        wrote = true;
    });
    auto [e1, d1] = read(loop, io, id, 0, 32768, 16384);  // overlay from the write cache
    CHECK(!e1);
    CHECK(d1 == fresh);
    auto [e0, d0] = read(loop, io, id, 0, 0, 65536);  // read-ahead chunk now cached
    CHECK(!e0);
    CHECK(std::memcmp(d0.data() + 32768, fresh.data(), fresh.size()) == 0);
    CHECK(!wait_handler(loop, [&](DiskIo::Handler h) { io.flush(id, h); }));
    CHECK(wrote);
    (void)hash_piece(loop, io, id, 0);  // consumes the hash state; cached blocks are dropped
    CHECK(io.stats().write_cache_bytes == 0);
    auto [e2, d2] = read(loop, io, id, 0, 32768, 16384);
    CHECK(!e2);
    CHECK(d2 == fresh);
}

TEST(disk_clear_piece_drops_cached_blocks) {
    TempDir dir("clear");
    Loop loop;
    Torrent t = make_torrent(65536, {fe("f.bin", 65536)}, 6);
    DiskIoConfig cfg = small_config();
    cfg.idle_flush_after = Millis(600000);
    DiskIo io(cfg, loop.poster());
    StorageId id = io.add_storage(params(t, dir.path));
    std::vector<Error> results;
    // Three of four blocks: the piece is incomplete so nothing is flushed yet.
    for (u32 off : {0u, 16384u, 32768u}) {
        const u8* src = t.data.data() + off;
        io.async_write(id, 0, off, Bytes(src, src + 16384), [&](Error e) { results.push_back(e); });
    }
    io.clear_piece(id, 0);
    loop.run_until([&] { return results.size() == 3; });
    for (const auto& e : results) CHECK(e.code == Errc::aborted || !e);
    CHECK(io.stats().write_cache_bytes == 0);
}

TEST(disk_recheck_detects_corruption) {
    TempDir dir("recheck");
    Loop loop;
    Torrent t = awkward_torrent(7);
    {
        DiskIo io(small_config(), loop.poster());
        StorageId id = io.add_storage(params(t, dir.path));
        CHECK(!write_all(loop, io, id, t));
    }  // destructor flushes and closes
    const FileLayout& L = *t.layout;
    // Corrupt one byte of d.bin (file 4) at its middle; truncate e.bin (file 6).
    const FileEntry& d = L.file(4);
    corrupt_byte(dir.sub(d.path), 50000);
    const u32 bad_piece = static_cast<u32>((d.offset + 50000) / L.piece_length());
    {
        std::error_code ec;
        std::filesystem::resize_file(fs::to_path(dir.sub(L.file(6).path)), 100, ec);
        CHECK(!ec);
    }
    DiskIo io(small_config(), loop.poster());
    StorageId id = io.add_storage(params(t, dir.path));
    u32 last_progress = 0;
    bool done = false;
    Bitfield have;
    io.async_check_files(
        id,
        [&t](u32 p) {
            ExpectedPieceHash e;
            e.has_v1 = true;
            e.v1 = t.piece_hash(p);
            return e;
        },
        [&](u32 c, u32 n) {
            CHECK(c <= n);
            CHECK(c >= last_progress);
            last_progress = c;
        },
        [&](Error e, Bitfield b) {
            CHECK(!e);
            have = std::move(b);
            done = true;
        });
    REQUIRE(loop.run_until([&] { return done; }));
    CHECK_EQ(last_progress, L.num_pieces());
    for (u32 p = 0; p < L.num_pieces(); ++p) {
        bool touches_e = L.file_piece_range(6).first <= p && p < L.file_piece_range(6).end;
        bool expect = p != bad_piece && !touches_e;
        // The first piece of e.bin keeps its first 100 bytes, but still fails.
        CHECK_EQ(have.get(p), expect);
    }
    // Delete a file entirely: its pieces go missing via the fast path.
    std::error_code ec;
    std::filesystem::remove(fs::to_path(dir.sub(L.file(2).path)), ec);
    auto [e2, have2] = check(loop, io, id, t);
    CHECK(!e2);
    for (u32 p = L.file_piece_range(2).first; p < L.file_piece_range(2).end; ++p) CHECK(!have2.get(p));
    CHECK(have2.get(0) == false);  // piece 0 includes the start of b.bin
}

TEST(disk_v2_hashes_and_recheck) {
    TempDir dir("v2");
    Loop loop;
    const u32 pl = 32768;
    Torrent t = make_torrent(pl,
                             {fe("v2/a", 40000), fe(".pad/a", 2 * pl - 40000, true), fe("v2/b", 10),
                              fe(".pad/b", pl - 10, true), fe("v2/c", 5 * pl), fe("v2/d", 16384 * 3 + 7)},
                             8);
    REQUIRE(t.layout->v2_aligned());
    DiskIo io(small_config(), loop.poster());
    StorageParams sp = params(t, dir.path);
    sp.v2_hashes = true;
    Error err;
    StorageId id = io.add_storage(sp, &err);
    REQUIRE(id != kInvalidStorage);
    CHECK(!write_all(loop, io, id, t));
    for (u32 p = 0; p < t.layout->num_pieces(); ++p) {
        HashResult h = hash_piece(loop, io, id, p);
        CHECK(!h.error);
        CHECK(h.v1 == t.piece_hash(p));  // hybrid: v1 covers the zero padding
        CHECK(h.v2 == t.v2_blocks(p));
        const FileEntry& f = t.layout->file(static_cast<size_t>(t.layout->v2_file_of_piece(p)));
        CHECK(merkle::verify_piece(h.v2, t.v2_expected(p), f.size, pl));
    }
    // Pad files never reach the disk.
    CHECK(!fs::exists(dir.sub(".pad")));
    verify_files(t, dir.path);
    auto [ce, have] = check(loop, io, id, t, true, true);
    CHECK(!ce);
    CHECK(have.all());
    corrupt_byte(dir.sub("v2/c"), pl * 2 + 5);
    auto [ce2, have2] = check(loop, io, id, t, false, true);
    CHECK(!ce2);
    CHECK_EQ(have2.count(), size_t{t.layout->num_pieces() - 1});
    CHECK(!have2.get(t.layout->file_piece_range(4).first + 2));
    // v2 on an unaligned layout is refused up front.
    Torrent bad = make_torrent(pl, {fe("x", 100), fe("y", 100)}, 1);
    StorageParams bp = params(bad, dir.path);
    bp.v2_hashes = true;
    CHECK(io.add_storage(bp, &err) == kInvalidStorage);
    CHECK(err.code == Errc::invalid_argument);
}

TEST(disk_part_file_deselect_and_reselect) {
    TempDir dir("parts");
    Loop loop;
    // b.bin shares its first and last piece with a.bin and c.bin.
    Torrent t = make_torrent(65536, {fe("p/a.bin", 100000), fe("p/b.bin", 200000), fe("p/c.bin", 90000)}, 9);
    DiskIo io(small_config(), loop.poster());
    StorageParams sp = params(t, dir.path);
    sp.file_priorities = {1, 0, 1};
    StorageId id = io.add_storage(sp);
    // Download only pieces touching a.bin or c.bin.
    const FileLayout& L = *t.layout;
    std::vector<u32> wanted;
    for (u32 p = 0; p < L.num_pieces(); ++p) {
        auto fs_ = L.files_in_piece(p);
        if (std::find(fs_.begin(), fs_.end(), 0u) != fs_.end() || std::find(fs_.begin(), fs_.end(), 2u) != fs_.end())
            wanted.push_back(p);
    }
    CHECK(!write_blocks(loop, io, id, t, blocks_of(L, wanted)));
    for (u32 p : wanted) {
        HashResult h = hash_piece(loop, io, id, p);
        CHECK(!h.error);
        CHECK(h.v1 == t.piece_hash(p));  // b.bin's share is read back from the part file
    }
    CHECK(!fs::exists(dir.sub("p/b.bin")));
    CHECK(fs::exists(dir.sub("test.parts")));
    CHECK(file_equals(dir.sub("p/a.bin"), t.file_data(0)));
    CHECK(file_equals(dir.sub("p/c.bin"), t.file_data(2)));
    // Seeding reads of shared pieces come from the part file too.
    auto [re, data] = read(loop, io, id, wanted[1], 0, L.piece_size(wanted[1]));
    CHECK(!re);
    CHECK(data.size() == L.piece_size(wanted[1]) &&
          std::memcmp(data.data(), t.piece(wanted[1]).data(), data.size()) == 0);
    // Recheck with a fresh instance sees the same pieces.
    auto [ce, have] = check(loop, io, id, t);
    CHECK(!ce);
    CHECK_EQ(have.count(), wanted.size());
    // Select b.bin: its bytes move from the part file into place.
    CHECK(!wait_handler(loop, [&](DiskIo::Handler h) { io.set_file_priorities(id, {1, 1, 1}, h); }));
    CHECK(!fs::exists(dir.sub("test.parts")));
    REQUIRE(fs::exists(dir.sub("p/b.bin")));
    // Download the rest; the whole of b.bin is then correct.
    std::vector<u32> rest;
    for (u32 p = 0; p < L.num_pieces(); ++p)
        if (std::find(wanted.begin(), wanted.end(), p) == wanted.end()) rest.push_back(p);
    CHECK(!write_blocks(loop, io, id, t, blocks_of(L, rest)));
    CHECK(!wait_handler(loop, [&](DiskIo::Handler h) { io.flush(id, h); }));
    verify_files(t, dir.path);
    auto [ce2, have2] = check(loop, io, id, t);
    CHECK(!ce2);
    CHECK(have2.all());
    // Deselecting again keeps everything readable.
    CHECK(!wait_handler(loop, [&](DiskIo::Handler h) { io.set_file_priorities(id, {1, 0, 1}, h); }));
    auto [ce3, have3] = check(loop, io, id, t);
    CHECK(!ce3);
    CHECK(have3.all());
    // Wrong count is rejected.
    CHECK(wait_handler(loop, [&](DiskIo::Handler h) { io.set_file_priorities(id, {1}, h); }).code ==
          Errc::invalid_argument);
}

TEST(disk_move_rename_delete) {
    TempDir dir("move");
    Loop loop;
    Torrent t = awkward_torrent(10);
    DiskIo io(small_config(), loop.poster());
    const std::string src = dir.sub("src"), dst = dir.sub("dst/nested");
    StorageId id = io.add_storage(params(t, src));
    CHECK(!write_all(loop, io, id, t));
    auto [ce, have] = check(loop, io, id, t);  // also creates the empty files
    CHECK(have.all());
    u64 progress_total = 0;
    Error me = wait_handler(loop, [&](DiskIo::Handler h) {
        io.async_move(id, dst, [&](u64 d, u64 tot) { progress_total = std::max(progress_total, std::max(d, tot)); }, h);
    });
    CHECK(!me);
    CHECK_EQ(io.save_path(id), dst);
    verify_files(t, dst);
    CHECK(fs::exists(fs::join(dst, "t/empty.txt")));
    CHECK(!fs::exists(fs::join(src, "t")));  // emptied directories are removed
    auto [ce2, have2] = check(loop, io, id, t);
    CHECK(have2.all());
    // Moving onto existing files fails by default and changes nothing.
    const std::string third = dir.sub("third");
    REQUIRE(!fs::create_directories(fs::join(third, "t")));
    REQUIRE(!fs::write_file_atomic(fs::join(third, "t/a.bin"), std::string_view("other")));
    Error me2 = wait_handler(loop, [&](DiskIo::Handler h) { io.async_move(id, third, {}, h); });
    CHECK(me2.code == Errc::io_error);
    verify_files(t, dst);
    CHECK_EQ(io.save_path(id), dst);
    // replace_existing overwrites.
    CHECK(!wait_handler(loop, [&](DiskIo::Handler h) { io.async_move(id, third, {}, h, MovePolicy::replace_existing); }));
    verify_files(t, third);
    // Rename a file into a new directory; reads and rechecks follow it.
    CHECK(!wait_handler(loop, [&](DiskIo::Handler h) { io.async_rename_file(id, 2, "renamed/b2.bin", h); }));
    CHECK(file_equals(fs::join(third, "renamed/b2.bin"), t.file_data(2)));
    CHECK(!fs::exists(fs::join(third, "t/sub/b.bin")));
    auto [re, data] = read(loop, io, id, 1, 0, t.layout->piece_size(1));
    CHECK(!re);
    CHECK(data.size() == t.layout->piece_size(1) && std::memcmp(data.data(), t.piece(1).data(), data.size()) == 0);
    auto [ce3, have3] = check(loop, io, id, t);
    CHECK(have3.all());
    CHECK(wait_handler(loop, [&](DiskIo::Handler h) { io.async_rename_file(id, 0, "../escape", h); }).code ==
          Errc::invalid_argument);
    CHECK(wait_handler(loop, [&](DiskIo::Handler h) { io.async_rename_file(id, 0, "renamed/B2.BIN", h); }).code ==
          Errc::invalid_argument);
    // Delete everything, including the directories we created.
    CHECK(!wait_handler(loop, [&](DiskIo::Handler h) { io.async_delete_files(id, h); }));
    CHECK(!fs::exists(fs::join(third, "t")));
    CHECK(!fs::exists(fs::join(third, "renamed")));
    auto [ce4, have4] = check(loop, io, id, t);
    CHECK(have4.none());
}

TEST(disk_remove_storage_and_invalid_args) {
    TempDir dir("remove");
    Loop loop;
    Torrent t = awkward_torrent(11);
    DiskIo io(small_config(), loop.poster());
    StorageId id = io.add_storage(params(t, dir.path));
    Error e;
    bool done = false;
    io.async_write(id, t.layout->num_pieces(), 0, Bytes(10), [&](Error x) { e = x; done = true; });
    loop.run_until([&] { return done; });
    CHECK(e.code == Errc::invalid_argument);
    done = false;
    io.async_write(id, 0, 32760, Bytes(100), [&](Error x) { e = x; done = true; });
    loop.run_until([&] { return done; });
    CHECK(e.code == Errc::invalid_argument);
    auto [re, rd] = read(loop, io, id, 0, 0, 0);
    CHECK(re.code == Errc::invalid_argument);
    // Writes queued before removal are flushed; later calls fail cleanly.
    CHECK(!write_blocks(loop, io, id, t, blocks_of(*t.layout, {0})));
    CHECK(!wait_handler(loop, [&](DiskIo::Handler h) { io.remove_storage(id, h); }));
    CHECK(file_equals(dir.sub("t/a.bin"), t.file_data(0)));
    done = false;
    io.async_write(id, 0, 0, Bytes(10), [&](Error x) { e = x; done = true; });
    loop.run_until([&] { return done; });
    CHECK(e.code == Errc::invalid_argument);
    HashResult h = hash_piece(loop, io, id, 0);
    CHECK(h.error.code == Errc::invalid_argument);
    // Bad layouts / params are refused.
    StorageParams bad = params(t, dir.path);
    bad.file_priorities = {1, 1};
    CHECK(io.add_storage(bad, &e) == kInvalidStorage);
    CHECK(e.code == Errc::invalid_argument);
    bad = params(t, "");
    CHECK(io.add_storage(bad, &e) == kInvalidStorage);
}

TEST(disk_error_mapping) {
    TempDir dir("errors");
    Loop loop;
    Torrent t = make_torrent(16384, {fe("ro/file.bin", 16384 * 2)}, 12);
    DiskIo io(small_config(), loop.poster());
    StorageId id = io.add_storage(params(t, dir.path));
    // The save path is a regular file: directories can't be created.
    {
        REQUIRE(!fs::write_file_atomic(dir.sub("blocker"), std::string_view("x")));
        StorageId bad = io.add_storage(params(t, dir.sub("blocker")));
        Error e = write_blocks(loop, io, bad, t, blocks_of(*t.layout, {0}));
        CHECK(e.code == Errc::io_error || e.code == Errc::file_not_found || e.code == Errc::permission_denied);
        CHECK(e.message().find("blocker") != std::string::npos);
        CHECK(io.storage_error(bad));
        DiskStats s = io.stats();
        bool listed = false;
        for (auto& [sid, se] : s.storage_errors) listed = listed || sid == bad;
        CHECK(listed);
        // The hash of a piece whose write failed reports that failure.
        HashResult h = hash_piece(loop, io, bad, 0);
        CHECK(h.error || h.v1 != t.piece_hash(0));
        io.clear_error(bad);
        CHECK(!io.storage_error(bad));
    }
    // A read-only existing file: writes fail with permission_denied and the path.
    CHECK(!write_blocks(loop, io, id, t, blocks_of(*t.layout, {0})));
    CHECK(!wait_handler(loop, [&](DiskIo::Handler h) { io.release_files(id, h); }));
    const std::string path = dir.sub("ro/file.bin");
    set_read_only(path, true);
    if (!running_as_root()) {
        Error e = write_blocks(loop, io, id, t, blocks_of(*t.layout, {1}));
        CHECK(e.code == Errc::permission_denied);
        CHECK(e.message().find("file.bin") != std::string::npos);
        std::fprintf(stderr, "    mapped error: %s\n", e.message().c_str());
        // Reading (seeding) a read-only file still works.
        auto [re, data] = read(loop, io, id, 0, 0, 16384);
        CHECK(!re);
    }
    set_read_only(path, false);
    // Reading data that was never written is an error for seeding reads.
    TempDir other("errors-missing");
    StorageId missing = io.add_storage(params(t, other.path));
    auto [me, md] = read(loop, io, missing, 0, 0, 100);
    CHECK(me.code == Errc::file_not_found);
    CHECK(me.message().find("file.bin") != std::string::npos);
}

TEST(disk_cache_pressure_and_throttle) {
    TempDir dir("pressure");
    Loop loop;
    // 4 MiB pieces, many partially written at once, with a small cache:
    // partial pieces must be written out and hashed back from disk.
    const u32 pl = 4u << 20;
    Torrent t = make_torrent(pl, {fe("big.bin", u64{pl} * 12)}, 13);
    DiskIoConfig cfg = small_config();
    cfg.cache_size = 16u << 20;
    DiskIo io(cfg, loop.poster());
    StorageId id = io.add_storage(params(t, dir.path));
    // First 3/4 of every piece, interleaved across pieces.
    std::vector<BlockRef> head, tail;
    for (u32 off = 0; off < pl; off += kBlockSize)
        for (u32 p = 0; p < t.layout->num_pieces(); ++p) (off < pl / 4 * 3 ? head : tail).push_back({p, off, kBlockSize});
    // Behave like the engine: stop issuing writes while asked to throttle.
    bool saw_throttle = false;
    u64 max_cache = 0;
    size_t done = 0;
    Error first;
    for (const auto& b : head) {
        const u8* src = t.data.data() + t.layout->piece_offset(b.piece) + b.offset;
        io.async_write(id, b.piece, b.offset, Bytes(src, src + b.len), [&](Error e) {
            if (e && !first) first = e;
            ++done;
        });
        DiskStats s = io.stats();
        max_cache = std::max(max_cache, s.write_cache_bytes);
        while (io.should_throttle_downloads()) {
            saw_throttle = true;
            loop.run_until([] { return false; }, Millis(1));
        }
    }
    std::fprintf(stderr, "    pressure: peak write cache %.1f MB of %.1f MB, throttled: %s\n", max_cache / 1e6,
                 io.stats().cache_limit / 1e6, saw_throttle ? "yes" : "no");
    CHECK(max_cache <= io.stats().cache_limit);
    if (max_cache > io.stats().cache_limit * 3 / 4 * 7 / 8) CHECK(saw_throttle);
    CHECK(!write_blocks(loop, io, id, t, tail));
    REQUIRE(loop.run_until([&] { return done == head.size(); }));
    CHECK(!first);
    for (u32 p = 0; p < t.layout->num_pieces(); ++p) {
        HashResult h = hash_piece(loop, io, id, p);
        CHECK(!h.error);
        CHECK(h.v1 == t.piece_hash(p));
    }
    CHECK(!io.should_throttle_downloads());
}

TEST(disk_concurrency_stress) {
    TempDir dir("stress");
    Loop loop;
    // Several storages, thousands of blocks in random order, hashes requested
    // as soon as each piece's last block is written, reads of finished pieces
    // interleaved, all in flight at once.
    std::vector<Torrent> ts;
    ts.push_back(make_torrent(65536, {fe("s0/a", 12000000), fe("s0/b", 17), fe("s0/c", 6500000)}, 21));
    ts.push_back(make_torrent(16384, {fe("s1/x", 9000000)}, 22));
    ts.push_back(make_torrent(262144, {fe("s2/y", 1), fe("s2/z", 16000000), fe("s2/w", 333333)}, 23));
    DiskIo io(small_config(), loop.poster());
    std::vector<StorageId> ids;
    for (size_t i = 0; i < ts.size(); ++i) ids.push_back(io.add_storage(params(ts[i], dir.sub("st" + std::to_string(i)))));
    struct Op {
        size_t t;
        BlockRef b;
    };
    std::vector<Op> ops;
    for (size_t i = 0; i < ts.size(); ++i)
        for (const auto& b : blocks_of(*ts[i].layout, all_pieces(*ts[i].layout))) ops.push_back({i, b});
    std::mt19937_64 rng(99);
    std::shuffle(ops.begin(), ops.end(), rng);
    std::vector<std::vector<u32>> remaining(ts.size());
    for (size_t i = 0; i < ts.size(); ++i) {
        remaining[i].resize(ts[i].layout->num_pieces());
        for (u32 p = 0; p < ts[i].layout->num_pieces(); ++p)
            remaining[i][p] = static_cast<u32>(blocks_of(*ts[i].layout, {p}).size());
    }
    size_t writes_done = 0, hashes_done = 0, hashes_expected = 0, reads_done = 0, reads_issued = 0, failures = 0;
    for (const Op& op : ops) {
        const Torrent& t = ts[op.t];
        const u8* src = t.data.data() + t.layout->piece_offset(op.b.piece) + op.b.offset;
        io.async_write(ids[op.t], op.b.piece, op.b.offset, Bytes(src, src + op.b.len), [&](Error e) {
            if (e) ++failures;
            ++writes_done;
        });
        if (--remaining[op.t][op.b.piece] == 0) {
            ++hashes_expected;
            const u32 p = op.b.piece;
            const size_t ti = op.t;
            io.async_hash_piece(ids[ti], p, [&, ti, p](Error e, Hash20 v1, std::vector<Hash32>) {
                if (e || v1 != ts[ti].piece_hash(p)) ++failures;
                ++hashes_done;
                // Once verified, read random blocks back while everything else is in flight.
                const u32 ps = ts[ti].layout->piece_size(p);
                for (int k = 0; k < 3; ++k) {
                    const u32 off = static_cast<u32>(random_u64() % ps);
                    const u32 len = std::min<u32>(kBlockSize, ps - off);
                    ++reads_issued;
                    io.async_read(ids[ti], p, off, len, [&, ti, p, off, len](Error re, Bytes d) {
                        if (re || d.size() != len || std::memcmp(d.data(), ts[ti].piece(p).data() + off, len) != 0)
                            ++failures;
                        ++reads_done;
                    });
                }
            });
        }
    }
    REQUIRE(loop.run_until(
        [&] { return writes_done == ops.size() && hashes_done == hashes_expected && reads_done == reads_issued; }));
    CHECK_EQ(failures, size_t{0});
    std::fprintf(stderr, "    stress: %zu writes, %zu hashes, %zu reads\n", ops.size(), hashes_done, reads_done);
    for (size_t i = 0; i < ts.size(); ++i) verify_files(ts[i], dir.sub("st" + std::to_string(i)));
}

TEST(disk_shutdown_flushes_pending_writes) {
    TempDir dir("shutdown");
    Loop loop;
    Torrent t = make_torrent(1u << 20, {fe("f.bin", (1u << 20) * 3)}, 31);
    {
        DiskIoConfig cfg = small_config();
        cfg.idle_flush_after = Millis(600000);
        DiskIo io(cfg, loop.poster());
        StorageId id = io.add_storage(params(t, dir.path));
        // Incomplete pieces sit in the cache...
        auto blocks = blocks_of(*t.layout, all_pieces(*t.layout));
        blocks.pop_back();
        for (const auto& b : blocks) {
            const u8* src = t.data.data() + t.layout->piece_offset(b.piece) + b.offset;
            io.async_write(id, b.piece, b.offset, Bytes(src, src + b.len), {});
        }
    }  // ...and must reach the disk when DiskIo goes away.
    auto got = slurp(dir.sub("f.bin"));
    REQUIRE(got.has_value());
    REQUIRE(got->size() >= t.data.size() - kBlockSize);
    CHECK(std::memcmp(got->data(), t.data.data(), t.data.size() - kBlockSize) == 0);
}

TEST(disk_move_across_volumes) {
    // Exercises copy + verify + delete. Needs a directory on another volume:
    // MONSOON_TEST_OTHER_VOLUME, or /dev/shm on Linux when it is a different
    // file system from the working directory.
    std::string other;
    if (const char* v = std::getenv("MONSOON_TEST_OTHER_VOLUME")) other = v;
#ifndef _WIN32
    if (other.empty()) {
        struct stat a {}, b {};
        if (::stat(".", &a) == 0 && ::stat("/dev/shm", &b) == 0 && a.st_dev != b.st_dev && ::access("/dev/shm", W_OK) == 0)
            other = "/dev/shm";
    }
#endif
    if (other.empty()) {
        std::fprintf(stderr, "    skipped: no second volume (set MONSOON_TEST_OTHER_VOLUME)\n");
        return;
    }
    TempDir src("xvol");
    const std::string dest = fs::join(other, "mn-storage-xvol-" + std::to_string(random_u64() % 1000000000));
    struct Cleanup {
        std::string p;
        ~Cleanup() {
            std::error_code ec;
            std::filesystem::remove_all(fs::to_path(p), ec);
        }
    } cleanup{dest};
    Loop loop;
    // Includes a sparse-friendly all-zero region and an empty file.
    Torrent t = awkward_torrent(81);
    std::fill(t.data.begin() + 72000, t.data.begin() + 160000, u8{0});
    DiskIo io(small_config(), loop.poster());
    StorageParams sp = params(t, src.path);
    sp.file_priorities = {1, 1, 1, 1, 1, 1, 0};  // e.bin unwanted: its bytes live in the part file
    StorageId id = io.add_storage(sp);
    CHECK(!write_all(loop, io, id, t));
    auto [ce, have] = check(loop, io, id, t);
    CHECK(have.all());
    u64 last_done = 0, last_total = 0;
    Error me = wait_handler(loop, [&](DiskIo::Handler h) {
        io.async_move(id, dest, [&](u64 d, u64 tot) {
            CHECK(d >= last_done);
            last_done = d;
            last_total = tot;
        }, h);
    });
    CHECK(!me);
    CHECK(last_total > 0 && last_done == last_total);
    for (size_t i = 0; i + 1 < t.layout->num_files(); ++i)
        if (t.layout->file(i).size) CHECK(file_equals(fs::join(dest, t.layout->file(i).path), t.file_data(i)));
    CHECK(fs::exists(fs::join(dest, "test.parts")));
    CHECK(!fs::exists(src.sub("t")));
    CHECK(!fs::exists(src.sub("test.parts")));
    auto [ce2, have2] = check(loop, io, id, t);
    CHECK(have2.all());
    // And back again.
    CHECK(!wait_handler(loop, [&](DiskIo::Handler h) { io.async_move(id, src.sub("back"), {}, h); }));
    auto [ce3, have3] = check(loop, io, id, t);
    CHECK(have3.all());
}

TEST(disk_long_unicode_paths) {
    // Deep paths well past Windows' 260-character MAX_PATH, non-ASCII names.
    TempDir dir("long");
    Loop loop;
    std::string deep;
    for (int i = 0; i < 6; ++i) deep += std::string(50, static_cast<char>('a' + i)) + "/";
    Torrent t = make_torrent(16384, {fe(deep + "ünïcødé 文件 🎵.bin", 40000), fe(deep + "x.txt", 3)}, 51);
    DiskIo io(small_config(), loop.poster());
    StorageId id = io.add_storage(params(t, dir.path));
    CHECK(!write_all(loop, io, id, t));
    auto [ce, have] = check(loop, io, id, t);
    CHECK(!ce);
    CHECK(have.all());
    CHECK(storage::detail::stat_path(dir.sub(deep + "ünïcødé 文件 🎵.bin")).size == 40000);
    CHECK(!wait_handler(loop, [&](DiskIo::Handler h) { io.async_move(id, dir.sub("moved"), {}, h); }));
    auto [ce2, have2] = check(loop, io, id, t);
    CHECK(have2.all());
    CHECK(!wait_handler(loop, [&](DiskIo::Handler h) { io.async_delete_files(id, h); }));
    CHECK(!storage::detail::stat_path(dir.sub("moved/" + deep.substr(0, 50))).exists);
}

TEST(disk_allocation_modes_and_attributes) {
    TempDir dir("alloc");
    Loop loop;
    Torrent t = make_torrent(65536, {fe("f/big.bin", 65536 * 8), fe("f/tool.sh", 100)}, 61);
    std::vector<FileEntry> files = t.layout->files();
    files[1].executable = true;
    t.layout = std::make_shared<FileLayout>(65536, files);
    {
        DiskIo io(small_config(), loop.poster());
        StorageParams sp = params(t, dir.sub("full"));
        sp.allocation = Allocation::full;
        StorageId id = io.add_storage(sp);
        // Write only the first piece: the file already has its full size.
        CHECK(!write_blocks(loop, io, id, t, blocks_of(*t.layout, {0})));
        CHECK_EQ(storage::detail::stat_path(dir.sub("full/f/big.bin")).size, u64{65536 * 8});
    }
    {
        DiskIo io(small_config(), loop.poster());
        StorageId id = io.add_storage(params(t, dir.sub("sparse")));
        CHECK(!write_blocks(loop, io, id, t, blocks_of(*t.layout, {3})));
        // Sparse: the file only reaches as far as written.
        CHECK_EQ(storage::detail::stat_path(dir.sub("sparse/f/big.bin")).size, u64{65536 * 4});
        CHECK(!write_all(loop, io, id, t));
        verify_files(t, dir.sub("sparse"));
#ifdef _WIN32
        DWORD attrs = GetFileAttributesW(utf8_to_wide(dir.sub("sparse/f/big.bin")).c_str());
        CHECK((attrs & FILE_ATTRIBUTE_SPARSE_FILE) != 0);
#else
        struct stat st {};
        CHECK(::stat(dir.sub("sparse/f/tool.sh").c_str(), &st) == 0);
        CHECK((st.st_mode & S_IXUSR) != 0);
        CHECK(::stat(dir.sub("sparse/f/big.bin").c_str(), &st) == 0);
        CHECK((st.st_mode & S_IXUSR) == 0);
#endif
    }
}

TEST(disk_symlinks_bep47) {
    TempDir dir("symlink");
    Loop loop;
    std::vector<FileEntry> files = {fe("s/real.bin", 1000), fe("s/sub/link", 0), fe("s/evil", 0)};
    files[1].symlink_target = "../real.bin";
    files[2].symlink_target = "../../outside";
    Torrent t = make_torrent(16384, files, 71);
    DiskIo io(small_config(), loop.poster());
    StorageId id = io.add_storage(params(t, dir.path));
    CHECK(!write_all(loop, io, id, t));
    auto [ce, have] = check(loop, io, id, t);
    CHECK(have.all());
    // A target escaping the torrent is never created.
    CHECK(!storage::detail::stat_path(dir.sub("s/evil")).exists);
    auto link = storage::detail::stat_path(dir.sub("s/sub/link"));
#ifdef _WIN32
    // Needs Developer Mode or the symlink privilege; failure is only a warning.
    if (link.exists) CHECK(link.is_symlink);
#else
    CHECK(link.exists && link.is_symlink);
    CHECK(file_equals(dir.sub("s/sub/link"), t.file_data(0)));
#endif
}

TEST(disk_throughput_benchmark) {
    if (std::getenv("MONSOON_SKIP_BENCH")) return;  // e.g. under sanitizers
    TempDir dir("bench");
    Loop loop;
    const u32 pl = 4u << 20;
    const u64 total = u64{512} << 20;
    Torrent t = make_torrent(pl, {fe("bench/a.bin", total / 2), fe("bench/b.bin", total / 2)}, 41);
    std::vector<Hash20> expected(t.layout->num_pieces());
    for (u32 p = 0; p < t.layout->num_pieces(); ++p) expected[p] = t.piece_hash(p);
    // Pre-built blocks so the timed loop measures DiskIo, not the test.
    auto blocks = blocks_of(*t.layout, all_pieces(*t.layout));
    std::vector<Bytes> payload;
    payload.reserve(blocks.size());
    for (const auto& b : blocks) {
        const u8* src = t.data.data() + t.layout->piece_offset(b.piece) + b.offset;
        payload.emplace_back(src, src + b.len);
    }
    DiskIo io(DiskIoConfig{}, loop.poster());
    StorageId id = io.add_storage(params(t, dir.path));
    std::vector<Hash20> got(t.layout->num_pieces());
    size_t done = 0, hashed = 0;
    bool ok = true;
    auto t0 = std::chrono::steady_clock::now();
    for (size_t i = 0; i < blocks.size(); ++i) {
        const auto& b = blocks[i];
        io.async_write(id, b.piece, b.offset, std::move(payload[i]), [&](Error e) {
            ok = ok && !e;
            ++done;
        });
        if (b.offset + b.len == t.layout->piece_size(b.piece))
            io.async_hash_piece(id, b.piece, [&, p = b.piece](Error e, Hash20 v1, std::vector<Hash32>) {
                ok = ok && !e;
                got[p] = v1;
                ++hashed;
            });
        while (io.should_throttle_downloads()) loop.run_until([] { return false; }, Millis(1));
    }
    REQUIRE(loop.run_until([&] { return done == blocks.size() && hashed == t.layout->num_pieces(); }));
    const double write_s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    DiskStats s = io.stats();
    CHECK(ok);
    CHECK(got == expected);
    // Recheck (files are likely in the OS page cache, so this measures the
    // read+hash pipeline rather than the device).
    t0 = std::chrono::steady_clock::now();
    auto [ce, have] = check(loop, io, id, t);
    const double check_s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    CHECK(have.all());
    // Seeding reads: sequential 16 KiB requests across the torrent.
    t0 = std::chrono::steady_clock::now();
    size_t reads = 0, issued = 0;
    for (u32 p = 0; p < t.layout->num_pieces(); ++p)
        for (u32 off = 0; off < pl; off += kBlockSize) {
            ++issued;
            io.async_read(id, p, off, kBlockSize, [&](Error e, Bytes) {
                ok = ok && !e;
                ++reads;
            });
        }
    REQUIRE(loop.run_until([&] { return reads == issued; }));
    const double read_s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    DiskStats s2 = io.stats();
    const double mb = static_cast<double>(total) / 1e6;
    std::fprintf(stderr,
                 "    bench: download (write+hash) %.0f MB/s, read back during download %llu bytes, "
                 "write p95 %.2f ms, %zu threads\n",
                 mb / write_s, static_cast<unsigned long long>(s.total_read), s.write_latency_p95_ms, s.threads);
    std::fprintf(stderr, "    bench: recheck %.0f MB/s, seeding reads %.0f MB/s (read-cache hit rate %.0f%%)\n",
                 mb / check_s, mb / read_s, s2.read_cache_hit_rate * 100);
}
