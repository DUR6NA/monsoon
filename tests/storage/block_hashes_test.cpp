// DiskIo::async_block_hashes: BEP 52 block hashes read back from disk, also
// for storages that only compute SHA-1 on the write path (hybrid torrents).
#include "storage_test_util.hpp"

using namespace mn;
using namespace mn::storage;
using namespace mn::storage::test_util;

namespace {

DiskIoConfig small_config() {
    DiskIoConfig c;
    c.threads = 2;
    return c;
}

HashResult block_hashes(Loop& loop, DiskIo& io, StorageId id, u32 piece) {
    HashResult r;
    bool done = false;
    io.async_block_hashes(id, piece, [&](Error e, Hash20 v1, std::vector<Hash32> v2) {
        r = {std::move(e), v1, std::move(v2)};
        done = true;
    });
    REQUIRE(loop.run_until([&] { return done; }));
    return r;
}

}  // namespace

TEST(disk_block_hashes_from_disk) {
    TempDir dir("blockhashes");
    Loop loop;
    const u32 pl = 32768;
    Torrent t = make_torrent(pl,
                             {fe("v2/a", 40000), fe(".pad/a", 2 * pl - 40000, true), fe("v2/b", 10),
                              fe(".pad/b", pl - 10, true), fe("v2/c", 5 * pl), fe("v2/d", 16384 * 3 + 7)},
                             21);
    REQUIRE(t.layout->v2_aligned());
    DiskIo io(small_config(), loop.poster());
    StorageParams sp = params(t, dir.path);
    sp.v1_hashes = true;
    sp.v2_hashes = false;  // like a hybrid torrent: SHA-1 only while downloading
    Error err;
    StorageId id = io.add_storage(sp, &err);
    REQUIRE(id != kInvalidStorage);
    CHECK(!write_all(loop, io, id, t));
    for (u32 p = 0; p < t.layout->num_pieces(); ++p) {
        CHECK(hash_piece(loop, io, id, p).v2.empty());  // the write path computed no block hashes
        HashResult h = block_hashes(loop, io, id, p);
        CHECK(!h.error);
        CHECK(h.v2 == t.v2_blocks(p));
        const FileEntry& f = t.layout->file(static_cast<size_t>(t.layout->v2_file_of_piece(p)));
        CHECK(merkle::verify_piece(h.v2, t.v2_expected(p), f.size, pl));
    }
    // Out of range.
    HashResult bad = block_hashes(loop, io, id, t.layout->num_pieces());
    CHECK(bad.error.code == Errc::invalid_argument);
    CHECK(bad.v2.empty());
    // A layout that isn't v2-aligned has no block hashes per piece.
    Torrent v1only = make_torrent(pl, {fe("x", 100), fe("y", 100)}, 3);
    TempDir dir2("blockhashes-v1");
    StorageParams sp1 = params(v1only, dir2.path);
    StorageId id1 = io.add_storage(sp1, &err);
    REQUIRE(id1 != kInvalidStorage);
    CHECK(block_hashes(loop, io, id1, 0).error.code == Errc::invalid_argument);
}
