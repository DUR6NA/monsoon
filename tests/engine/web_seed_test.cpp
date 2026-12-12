#include <filesystem>

#include "base/bencode.hpp"
#include "base/fs.hpp"
#include "base/strings.hpp"
#include "base/test.hpp"
#include "engine/creator.hpp"
#include "engine/metainfo.hpp"
#include "engine/web_seed.hpp"
#include "storage/file_layout.hpp"

using namespace mn;
using namespace mn::engine;

namespace {

using Headers = std::vector<std::pair<std::string, std::string>>;

std::shared_ptr<TorrentInfo> parse(const BValue& torrent) {
    Error err;
    std::string bytes = bencode(torrent);
    auto t = TorrentInfo::parse_torrent(as_bytes(bytes), err);
    if (!t) std::fprintf(stderr, "parse failed: %s\n", err.message().c_str());
    return t;
}

BValue file_entry(i64 length, std::vector<std::string> path, const char* attr = nullptr) {
    BValue f = BValue::make_dict();
    f.set("length", length);
    BValue p = BValue::make_list();
    for (auto& c : path) p.push(BValue(c));
    f.set("path", std::move(p));
    if (attr) f.set("attr", attr);
    return f;
}

// v1 multi-file torrent whose names are unsafe on disk (sanitized locally)
// and which has a BEP 47 pad file.
std::shared_ptr<TorrentInfo> unsafe_multi() {
    BValue info = BValue::make_dict();
    info.set("name", "Live: Set?");
    info.set("piece length", 16384);
    BValue files = BValue::make_list();
    files.push(file_entry(1000, {"CD 1", "a?.flac"}));
    files.push(file_entry(15384, {".pad", "15384"}, "p"));
    files.push(file_entry(5, {"b.txt"}));
    info.set("files", std::move(files));
    info.set("pieces", std::string(40, '\0'));  // 16389 bytes -> 2 pieces
    BValue t = BValue::make_dict();
    t.set("info", std::move(info));
    return parse(t);
}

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

TEST(web_seed_url_single_file) {
    BValue info = BValue::make_dict();
    info.set("name", "file one.bin");
    info.set("piece length", 16384);
    info.set("length", 100);
    info.set("pieces", std::string(20, '\0'));
    BValue t = BValue::make_dict();
    t.set("info", std::move(info));
    auto ti = parse(t);
    REQUIRE(ti);
    WebSeedNames n = web_seed_names(*ti);
    CHECK(!n.multi_file);
    CHECK_EQ(n.name, std::string("file one.bin"));
    // Used as is, unless it names a directory.
    CHECK_EQ(web_seed_file_url("http://h.example/x.bin", n, 0), std::string("http://h.example/x.bin"));
    CHECK_EQ(web_seed_file_url("http://h.example/dir/", n, 0), std::string("http://h.example/dir/file%20one.bin"));
    CHECK_EQ(web_seed_file_url("https://h.example/dir/?k=v#frag", n, 0),
             std::string("https://h.example/dir/file%20one.bin?k=v"));
}

TEST(web_seed_url_multi_file_uses_original_names) {
    auto ti = unsafe_multi();
    REQUIRE(ti);
    REQUIRE(ti->files().size() == 3u);
    CHECK(ti->files()[1].pad);
    CHECK(ti->files()[0].path != std::string("Live: Set?/CD 1/a?.flac"));  // sanitized on disk
    WebSeedNames n = web_seed_names(*ti);
    CHECK(n.multi_file);
    CHECK_EQ(n.name, std::string("Live: Set?"));
    REQUIRE(n.paths.size() == 3u);
    CHECK(n.paths[0] == (std::vector<std::string>{"CD 1", "a?.flac"}));
    CHECK(n.paths[1].empty());
    CHECK(n.paths[2] == (std::vector<std::string>{"b.txt"}));
    const std::string want0 = "http://m.example/mirror/Live%3A%20Set%3F/CD%201/a%3F.flac";
    CHECK_EQ(web_seed_file_url("http://m.example/mirror", n, 0), want0);
    CHECK_EQ(web_seed_file_url("http://m.example/mirror/", n, 0), want0);  // '/' added only if missing
    CHECK_EQ(web_seed_file_url("http://m.example/mirror?t=1", n, 2), std::string("http://m.example/mirror/Live%3A%20Set%3F/b.txt?t=1"));
}

TEST(web_seed_url_escapes_hostile_components) {
    WebSeedNames n;
    n.multi_file = true;
    n.name = "a/b";
    n.paths = {{"..", "x y", "%41", "\xC3\xA9t\xC3\xA9", "q?#&"}};
    CHECK_EQ(web_seed_file_url("http://h/", n, 0), std::string("http://h/a%2Fb/%2E%2E/x%20y/%2541/%C3%A9t%C3%A9/q%3F%23%26"));
    // Out-of-range file index: just the torrent directory.
    CHECK_EQ(web_seed_file_url("http://h", n, 7), std::string("http://h/a%2Fb"));
}

TEST(web_seed_names_created_torrents) {
    // Hybrid (v1 list with pad files) and v2-only (file tree, pads inserted by
    // the parser) both map every real file to "<name>/<path>".
    std::string dir = tmpdir("webseed-names");
    std::string root = fs::join(dir, "Album");
    write(fs::join(root, "01 intro.flac"), 40000, 1);
    write(fs::join(root, "sub/02 song.flac"), 70000, 2);
    write(fs::join(root, "cover.jpg"), 3000, 3);
    for (auto ver : {TorrentVersion::hybrid, TorrentVersion::v2, TorrentVersion::v1}) {
        CreateOptions o;
        o.source_path = root;
        o.version = ver;
        o.piece_length = 16384;
        o.web_seeds = {"http://ws.example/files/"};
        o.threads = 2;
        CreateResult r;
        REQUIRE(!create_torrent(o, r));
        Error err;
        auto ti = TorrentInfo::parse_torrent(as_bytes(r.torrent), err);
        REQUIRE(ti);
        CHECK_EQ(ti->web_seeds().size(), size_t(1));
        WebSeedNames n = web_seed_names(*ti);
        CHECK(n.multi_file);
        CHECK_EQ(n.name, std::string("Album"));
        int real = 0;
        for (size_t i = 0; i < ti->files().size(); ++i) {
            const auto& f = ti->files()[i];
            if (f.pad) {
                CHECK(n.paths[i].empty());
                continue;
            }
            ++real;
            // The sanitized path and the URL agree for safe names.
            std::string url = web_seed_file_url(ti->web_seeds()[0], n, i);
            std::string expect = "http://ws.example/files/" + f.path;
            replace_all(expect, " ", "%20");
            CHECK_EQ(url, expect);
        }
        CHECK_EQ(real, 3);
    }
    std::error_code ec;
    std::filesystem::remove_all(fs::to_path(dir), ec);
}

TEST(web_seed_segments_split_at_files_and_padding) {
    std::vector<storage::FileEntry> files(4);
    files[0].path = "t/a";
    files[0].size = 100;
    files[1].path = ".pad/28";
    files[1].size = 28;
    files[1].pad = true;
    files[2].path = "t/empty";
    files[2].size = 0;
    files[3].path = "t/c";
    files[3].size = 300;
    storage::FileLayout layout(64, files);
    // Spans a, the pad file and c; the empty file is skipped.
    auto s = web_seed_segments(layout, 90, 60);
    REQUIRE(s.size() == 3u);
    CHECK(s[0] == (WebSeedSegment{0, 90, 10, 0, false}));
    CHECK(s[1] == (WebSeedSegment{1, 0, 28, 10, true}));
    CHECK(s[2] == (WebSeedSegment{3, 0, 22, 38, false}));
    // Inside one file.
    s = web_seed_segments(layout, 200, 50);
    REQUIRE(s.size() == 1u);
    CHECK(s[0] == (WebSeedSegment{3, 72, 50, 0, false}));
    // Clipped at the end of the torrent; nothing past it.
    s = web_seed_segments(layout, 400, 1000);
    REQUIRE(s.size() == 1u);
    CHECK(s[0] == (WebSeedSegment{3, 272, 28, 0, false}));
    CHECK(web_seed_segments(layout, 428, 10).empty());
    CHECK(web_seed_segments(layout, 0, 0).empty());
    // The whole torrent: every byte accounted for, in order.
    s = web_seed_segments(layout, 0, layout.total_size());
    REQUIRE(s.size() == 3u);
    u64 total = 0;
    for (const auto& x : s) {
        CHECK_EQ(x.buffer_offset, total);
        total += x.length;
    }
    CHECK_EQ(total, layout.total_size());
}

TEST(web_seed_segments_multi_file_piece) {
    // A piece covering several small files becomes one range request per file.
    std::vector<storage::FileEntry> files(3);
    for (int i = 0; i < 3; ++i) {
        files[static_cast<size_t>(i)].path = "d/f" + std::to_string(i);
        files[static_cast<size_t>(i)].size = 5000;
    }
    storage::FileLayout layout(16384, files);
    auto s = web_seed_segments(layout, 0, layout.piece_size(0));
    REQUIRE(s.size() == 3u);
    CHECK(s[0] == (WebSeedSegment{0, 0, 5000, 0, false}));
    CHECK(s[1] == (WebSeedSegment{1, 0, 5000, 5000, false}));
    CHECK(s[2] == (WebSeedSegment{2, 0, 5000, 10000, false}));
    CHECK_EQ(web_seed_range(s[1].file_offset, s[1].length), std::string("bytes=0-4999"));
    CHECK_EQ(web_seed_range(1234, 1), std::string("bytes=1234-1234"));
}

TEST(web_seed_response_validation) {
    const u64 off = 1000, len = 500, size = 10000;
    CHECK(check_web_seed_response(206, {{"Content-Range", "bytes 1000-1499/10000"}, {"Content-Length", "500"}}, off, len, size).empty());
    CHECK(check_web_seed_response(206, {{"content-range", "bytes 1000-1499/*"}}, off, len, size).empty());
    // Wrong range, wrong size, missing or junk Content-Range.
    CHECK(!check_web_seed_response(206, {{"Content-Range", "bytes 0-499/10000"}}, off, len, size).empty());
    CHECK(!check_web_seed_response(206, {{"Content-Range", "bytes 1000-1499/9999"}}, off, len, size).empty());
    CHECK(!check_web_seed_response(206, {}, off, len, size).empty());
    CHECK(!check_web_seed_response(206, {{"Content-Range", "bytes 1000-/10000"}}, off, len, size).empty());
    CHECK(!check_web_seed_response(206, {{"Content-Range", "items 1000-1499/10000"}}, off, len, size).empty());
    CHECK(!check_web_seed_response(206, {{"Content-Range", "bytes 1000-1499/10000"}, {"Content-Length", "400"}}, off, len, size).empty());
    // Multipart is never what we asked for.
    CHECK(!check_web_seed_response(206, {{"Content-Range", "bytes 1000-1499/10000"}, {"Content-Type", "multipart/byteranges; boundary=x"}},
                                   off, len, size).empty());
    // 200: only when the request was the whole file.
    CHECK(!check_web_seed_response(200, {{"Content-Length", "10000"}}, off, len, size).empty());
    CHECK(check_web_seed_response(200, {{"Content-Length", "10000"}}, 0, size, size).empty());
    CHECK(check_web_seed_response(200, {}, 0, size, size).empty());
    CHECK(!check_web_seed_response(204, {}, 0, size, size).empty());
}

TEST(web_seed_retry_after_and_dedupe) {
    CHECK(parse_retry_after("120") == std::optional<Seconds>(Seconds(120)));
    CHECK(parse_retry_after(" 0 ") == std::optional<Seconds>(Seconds(0)));
    CHECK(parse_retry_after("999999999") == std::optional<Seconds>(Seconds(86400)));
    CHECK(!parse_retry_after("Wed, 21 Oct 2015 07:28:00 GMT"));
    CHECK(!parse_retry_after(""));
    CHECK(!parse_retry_after("-5"));
    std::vector<std::string> u = {"http://a/", "", "http://b/", "http://a/", "http://b/"};
    dedupe_web_seeds(u);
    CHECK(u == (std::vector<std::string>{"http://a/", "http://b/"}));
}
