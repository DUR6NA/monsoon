#include <filesystem>

#include "base/fs.hpp"
#include "base/test.hpp"
#include "crypto/sha1.hpp"
#include "engine/creator.hpp"
#include "engine/metainfo.hpp"

using namespace mn;
using namespace mn::engine;

namespace {
std::string tmpdir(const char* name) {
    auto p = std::filesystem::temp_directory_path() / "monsoon-tests" / name;
    std::filesystem::remove_all(p);
    std::filesystem::create_directories(p);
    return fs::to_utf8(p);
}
void write(const std::string& path, size_t n, u8 seed) {
    std::string s(n, '\0');
    for (size_t i = 0; i < n; ++i) s[i] = static_cast<char>((i * 7 + seed * 13) & 0xFF);
    fs::create_directories(fs::to_utf8(fs::to_path(path).parent_path()));
    REQUIRE(!fs::write_file_atomic(path, s));
}
}  // namespace

TEST(create_hybrid_folder) {
    std::string dir = tmpdir("create-hybrid");
    std::string root = fs::join(dir, "My Album");
    write(fs::join(root, "01 intro.flac"), 100000, 1);
    write(fs::join(root, "cover.jpg"), 3000, 2);
    write(fs::join(root, "sub/02 song.flac"), 250000, 3);
    write(fs::join(root, "empty.txt"), 0, 4);
    write(fs::join(root, ".hidden"), 10, 5);
    for (auto ver : {TorrentVersion::hybrid, TorrentVersion::v1, TorrentVersion::v2}) {
        CreateOptions o;
        o.source_path = root;
        o.version = ver;
        o.piece_length = 32768;
        o.tracker_tiers = {{"udp://tracker.example:1337/announce"}};
        o.threads = 3;
        CreateResult r;
        Error e = create_torrent(o, r);
        REQUIRE(!e);
        Error perr;
        auto t = TorrentInfo::parse_torrent(as_bytes(r.torrent), perr);
        REQUIRE(t);
        CHECK_EQ(t->num_real_files(), size_t(4));  // hidden file skipped
        CHECK_EQ(t->content_size(), u64(353000));
        CHECK_EQ(t->name(), std::string("My Album"));
        CHECK(t->has_all_piece_layers());
        CHECK_EQ(t->is_v1(), ver != TorrentVersion::v2);
        CHECK_EQ(t->is_v2(), ver != TorrentVersion::v1);
        CHECK(!r.magnet.empty());
    }
}

TEST(create_single_file_v1_hashes) {
    std::string dir = tmpdir("create-single");
    std::string file = fs::join(dir, "data.bin");
    write(file, 70000, 9);
    CreateOptions o;
    o.source_path = file;
    o.version = TorrentVersion::v1;
    o.piece_length = 32768;
    CreateResult r;
    REQUIRE(!create_torrent(o, r));
    Error perr;
    auto t = TorrentInfo::parse_torrent(as_bytes(r.torrent), perr);
    REQUIRE(t);
    auto bytes = fs::read_file(file);
    REQUIRE(bytes);
    CHECK(t->piece_hash_v1(2) == crypto::sha1(ByteSpan(*bytes).subspan(65536)));
    CHECK_EQ(t->files()[0].path, std::string("data.bin"));
}

TEST(auto_piece_size) {
    CHECK_EQ(auto_piece_length(1000), u32(16384));
    CHECK_EQ(auto_piece_length(4ull << 30), u32(4u << 20));
    CHECK_EQ(auto_piece_length(1ull << 50), u32(16u << 20));
}
