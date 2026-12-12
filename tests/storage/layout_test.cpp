#include <random>

#include "storage_test_util.hpp"

using namespace mn;
using namespace mn::storage;
using namespace mn::storage::test_util;

namespace {

// Byte-by-byte reference mapping: (file, file_offset) runs for a range.
std::vector<FileSlice> naive_map(const FileLayout& L, u32 piece, u64 off, u64 len) {
    std::vector<FileSlice> out;
    const u64 start = L.piece_offset(piece) + off;
    for (u64 pos = start; pos < start + len; ++pos) {
        u32 file = 0xFFFFFFFF;
        for (size_t i = 0; i < L.num_files(); ++i) {
            const auto& f = L.file(i);
            if (pos >= f.offset && pos < f.offset + f.size) {
                file = static_cast<u32>(i);
                break;
            }
        }
        const u64 fo = pos - L.file(file).offset;
        if (!out.empty() && out.back().file == file && out.back().file_offset + out.back().size == fo) {
            ++out.back().size;
        } else {
            out.push_back(FileSlice{file, fo, 1, pos - start, L.file(file).pad});
        }
    }
    return out;
}

bool same(const std::vector<FileSlice>& a, const std::vector<FileSlice>& b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i)
        if (a[i].file != b[i].file || a[i].file_offset != b[i].file_offset || a[i].size != b[i].size ||
            a[i].request_offset != b[i].request_offset || a[i].pad != b[i].pad)
            return false;
    return true;
}

}  // namespace

TEST(layout_basic_mapping) {
    FileLayout L(16384, {fe("a", 100), fe("empty1", 0), fe("b", 50000), fe("empty2", 0), fe("c", 1)});
    CHECK(!L.validate());
    CHECK_EQ(L.total_size(), u64{50101});
    CHECK_EQ(L.num_pieces(), 4u);
    CHECK_EQ(L.piece_size(0), 16384u);
    CHECK_EQ(L.piece_size(3), 50101u - 3 * 16384);
    CHECK_EQ(L.piece_size(4), 0u);
    CHECK_EQ(L.file(2).offset, u64{100});
    CHECK_EQ(L.file(4).offset, u64{50100});

    auto s = L.map_block(0, 0, 16384);
    REQUIRE(s.size() == 2);
    CHECK_EQ(s[0].file, 0u);
    CHECK_EQ(s[0].size, u64{100});
    CHECK_EQ(s[1].file, 2u);  // the empty file in between is skipped
    CHECK_EQ(s[1].file_offset, u64{0});
    CHECK_EQ(s[1].request_offset, u64{100});

    auto last = L.map_block(3, 0, L.piece_size(3));
    REQUIRE(last.size() == 2);
    CHECK_EQ(last[1].file, 4u);
    CHECK_EQ(last[1].size, u64{1});

    CHECK(L.file_piece_range(1).empty());
    CHECK(L.file_piece_range(3).empty());
    CHECK_EQ(L.file_piece_range(0).first, 0u);
    CHECK_EQ(L.file_piece_range(0).end, 1u);
    CHECK_EQ(L.file_piece_range(2).first, 0u);
    CHECK_EQ(L.file_piece_range(2).end, 4u);
    CHECK_EQ(L.file_piece_range(4).first, 3u);
    CHECK_EQ(L.file_piece_range(4).end, 4u);

    CHECK_EQ(L.file_index_at(0), size_t{0});
    CHECK_EQ(L.file_index_at(99), size_t{0});
    CHECK_EQ(L.file_index_at(100), size_t{2});
    CHECK_EQ(L.file_index_at(50100), size_t{4});
    CHECK_EQ(L.file_index_at(50101), size_t{5});
    auto fip = L.files_in_piece(0);
    CHECK_EQ(fip.size(), size_t{2});
    CHECK(!L.v2_aligned());
}

TEST(layout_piece_spanning_many_files) {
    std::vector<FileEntry> files;
    for (int i = 0; i < 40; ++i) files.push_back(fe("d/f" + std::to_string(i), 10));
    FileLayout L(256, files);
    CHECK_EQ(L.num_pieces(), 2u);
    CHECK_EQ(L.piece_size(1), 144u);
    auto s = L.map_block(0, 0, 256);
    CHECK_EQ(s.size(), size_t{26});  // 25 whole files + 6 bytes of the 26th
    CHECK_EQ(s.back().size, u64{6});
    auto s2 = L.map_block(1, 0, 144);
    CHECK_EQ(s2.front().file, 25u);
    CHECK_EQ(s2.front().file_offset, u64{6});
    CHECK_EQ(s2.front().size, u64{4});
}

TEST(layout_single_empty_and_tiny) {
    FileLayout empty(16384, {fe("x", 0)});
    CHECK_EQ(empty.num_pieces(), 0u);
    CHECK_EQ(empty.total_size(), u64{0});
    CHECK(!empty.validate());
    FileLayout one(16384, {fe("x", 1)});
    CHECK_EQ(one.num_pieces(), 1u);
    CHECK_EQ(one.piece_size(0), 1u);
}

TEST(layout_pad_files_and_v2) {
    // Hybrid-style: every data file starts on a 32 KiB boundary.
    const u32 pl = 32768;
    FileLayout L(pl, {fe("a", 40000), fe(".pad/0", 2 * pl - 40000, true), fe("b", 10), fe(".pad/1", pl - 10, true),
                      fe("c", 3 * pl)});
    CHECK(L.v2_aligned());
    CHECK(!L.validate(true));
    CHECK_EQ(L.num_pieces(), 6u);
    CHECK_EQ(L.pad_bytes_in_piece(0), 0u);
    CHECK_EQ(L.pad_bytes_in_piece(1), 2 * pl - 40000);
    CHECK_EQ(L.v2_piece_data_size(1), 40000u - pl);
    CHECK_EQ(L.v2_piece_data_size(2), 10u);
    CHECK_EQ(L.v2_file_of_piece(2), i64{2});
    CHECK_EQ(L.v2_file_of_piece(3), i64{4});
    CHECK_EQ(L.v2_piece_data_size(5), pl);
    auto s = L.map_block(1, 0, pl);
    REQUIRE(s.size() == 2);
    CHECK(!s[0].pad);
    CHECK(s[1].pad);
    // Unaligned layouts are rejected for v2.
    FileLayout bad(pl, {fe("a", 100), fe("b", 100)});
    CHECK(!bad.v2_aligned());
    CHECK(bad.validate(true).code == Errc::invalid_argument);
    FileLayout bad_pl(20000, {fe("a", 100)});
    CHECK(bad_pl.validate(true).code == Errc::invalid_argument);
}

TEST(layout_validate_rejects_unsafe_paths) {
    auto bad = [](std::vector<FileEntry> files) { return FileLayout(16384, std::move(files)).validate().code; };
    CHECK(bad({fe("../evil", 1)}) == Errc::invalid_argument);
    CHECK(bad({fe("a/../../evil", 1)}) == Errc::invalid_argument);
    CHECK(bad({fe("/abs", 1)}) == Errc::invalid_argument);
    CHECK(bad({fe("a\\b", 1)}) == Errc::invalid_argument);
    CHECK(bad({fe("C:x", 1)}) == Errc::invalid_argument);
    CHECK(bad({fe("a//b", 1)}) == Errc::invalid_argument);
    CHECK(bad({fe("a/./b", 1)}) == Errc::invalid_argument);
    CHECK(bad({fe("dir/CON.txt", 1)}) == Errc::invalid_argument);
    CHECK(bad({fe("trailing.", 1)}) == Errc::invalid_argument);
    CHECK(bad({fe("Readme", 1), fe("README", 1)}) == Errc::invalid_argument);
    CHECK(bad({fe("a", 1), fe("a/b", 1)}) == Errc::invalid_argument);
    CHECK(bad({fe("", 1)}) == Errc::invalid_argument);
    CHECK(FileLayout(0, {fe("a", 1)}).validate().code == Errc::invalid_argument);
    // Pad files may share names and are never checked against data files.
    CHECK(!FileLayout(16384, {fe("a", 1), fe(".pad/1", 5, true), fe(".pad/1", 5, true), fe("b", 1)}).validate());
    CHECK(!FileLayout(16384, {fe("dir/a.txt", 1), fe("dir/sub/b", 1), fe("ünïcødé/文件.bin", 1)}).validate());
}

TEST(layout_random_mapping_matches_naive) {
    std::mt19937_64 rng(77);
    for (int iter = 0; iter < 60; ++iter) {
        std::vector<FileEntry> files;
        int nf = 1 + static_cast<int>(rng() % 12);
        for (int i = 0; i < nf; ++i) {
            u64 size = (rng() % 4 == 0) ? 0 : rng() % 3000;
            files.push_back(fe("f" + std::to_string(i), size, rng() % 7 == 0));
        }
        const u32 pl = 1 + static_cast<u32>(rng() % 700);
        FileLayout L(pl, files);
        for (u32 p = 0; p < L.num_pieces(); ++p) {
            const u32 ps = L.piece_size(p);
            for (int k = 0; k < 4; ++k) {
                u64 off = rng() % ps;
                u64 len = 1 + rng() % (ps - off);
                CHECK(same(L.map_block(p, off, len), naive_map(L, p, off, len)));
            }
            CHECK(same(L.map_block(p, 0, ps), naive_map(L, p, 0, ps)));
        }
        // file_piece_range agrees with the mapping
        for (size_t i = 0; i < L.num_files(); ++i) {
            PieceRange r = L.file_piece_range(i);
            for (u32 p = 0; p < L.num_pieces(); ++p) {
                auto in = L.files_in_piece(p);
                bool listed = std::find(in.begin(), in.end(), static_cast<u32>(i)) != in.end();
                CHECK_EQ(listed, r.contains(p));
            }
        }
    }
}
