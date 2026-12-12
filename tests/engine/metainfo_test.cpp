#include <functional>

#include "base/bencode.hpp"
#include "base/test.hpp"
#include "crypto/sha1.hpp"
#include "crypto/sha256.hpp"
#include "engine/magnet.hpp"
#include "engine/metainfo.hpp"

using namespace mn;
using namespace mn::engine;

namespace {

std::string make_content(size_t n, u8 seed) {
    std::string s(n, '\0');
    for (size_t i = 0; i < n; ++i) s[i] = static_cast<char>((i * 131 + seed) & 0xFF);
    return s;
}

std::string v1_pieces(const std::string& data, u32 plen) {
    std::string out;
    for (size_t off = 0; off < data.size(); off += plen)
        out.append(crypto::sha1(std::string_view(data).substr(off, plen)).view());
    return out;
}

Hash32 pair(const Hash32& a, const Hash32& b) {
    crypto::Sha256 h;
    h.update(a.span());
    h.update(b.span());
    return h.finish();
}

// Reference BEP 52 merkle root over 16 KiB leaves, padded to a power of two,
// with at least piece_length/16KiB leaves.
Hash32 ref_root(const std::string& data, u32 plen, std::vector<Hash32>* layer) {
    std::vector<Hash32> leaves;
    for (size_t off = 0; off < data.size(); off += 16384)
        leaves.push_back(crypto::sha256(std::string_view(data).substr(off, 16384)));
    size_t per_piece = plen / 16384;
    size_t n = 1;
    while (n < leaves.size()) n *= 2;
    if (n < per_piece) n = per_piece;
    leaves.resize(n, Hash32{});
    std::vector<Hash32> level = leaves;
    size_t width = 1;
    while (level.size() > 1) {
        if (layer && width == per_piece) *layer = level;
        std::vector<Hash32> next(level.size() / 2);
        for (size_t i = 0; i < next.size(); ++i) next[i] = pair(level[2 * i], level[2 * i + 1]);
        level.swap(next);
        width *= 2;
    }
    if (layer && width == per_piece && layer->empty()) *layer = level;
    if (layer) {
        size_t pieces = (data.size() + plen - 1) / plen;
        layer->resize(pieces);
    }
    return level[0];
}

}  // namespace

TEST(metainfo_v1_multifile) {
    u32 plen = 32768;
    std::string a = make_content(40000, 1), b = make_content(30000, 2);
    BValue info = BValue::make_dict();
    info.set("name", "My Torrent: <stuff>");
    info.set("piece length", plen);
    BValue files = BValue::make_list();
    BValue fa = BValue::make_dict();
    fa.set("length", u64(a.size()));
    BValue pa = BValue::make_list();
    pa.push("dir");
    pa.push("a.txt");
    fa.set("path", std::move(pa));
    files.push(std::move(fa));
    BValue fb = BValue::make_dict();
    fb.set("length", u64(b.size()));
    BValue pb = BValue::make_list();
    pb.push("..");
    pb.push("CON.txt");
    fb.set("path", std::move(pb));
    files.push(std::move(fb));
    info.set("files", std::move(files));
    info.set("pieces", v1_pieces(a + b, plen));
    info.set("private", 1);
    BValue root = BValue::make_dict();
    root.set("announce", "udp://t.example:1337/announce");
    BValue al = BValue::make_list();
    BValue t0 = BValue::make_list();
    t0.push("udp://t.example:1337/announce");
    t0.push("https://t2.example/announce");
    al.push(std::move(t0));
    root.set("announce-list", std::move(al));
    root.set("info", info);
    std::string enc = bencode(root);

    Error err;
    auto t = TorrentInfo::parse_torrent(as_bytes(enc), err);
    REQUIRE(t);
    CHECK(t->is_v1());
    CHECK(!t->is_v2());
    CHECK(t->is_private());
    CHECK_EQ(t->info_hashes().v1->hex(), crypto::sha1(bencode(info)).hex());
    CHECK_EQ(t->num_pieces(), u32(3));
    CHECK_EQ(t->piece_size(2), u32(70000 - 65536));
    REQUIRE(t->files().size() == 2);
    CHECK_EQ(t->files()[0].path, std::string("My Torrent_ _stuff_/dir/a.txt"));
    CHECK_EQ(t->files()[1].path, std::string("My Torrent_ _stuff_/_/_CON.txt"));
    CHECK_EQ(t->files()[1].offset, u64(40000));
    CHECK_EQ(t->trackers().size(), size_t(2));
    CHECK(t->piece_hash_v1(1) == crypto::sha1(std::string_view(a + b).substr(32768, 32768)));
    // Round trip keeps the info-hash.
    auto again = TorrentInfo::parse_torrent(as_bytes(t->to_torrent_file()), err);
    REQUIRE(again);
    CHECK(again->info_hashes() == t->info_hashes());
}

TEST(metainfo_rejects_bad_input) {
    Error err;
    CHECK(!TorrentInfo::parse_torrent(as_bytes("garbage"), err));
    CHECK(!TorrentInfo::parse_torrent(as_bytes("d4:infod4:name1:aee"), err));
    // pieces length mismatch
    BValue info = BValue::make_dict();
    info.set("name", "x");
    info.set("piece length", 16384);
    info.set("length", 20000);
    info.set("pieces", std::string(20, 'a'));
    BValue root = BValue::make_dict();
    root.set("info", info);
    CHECK(!TorrentInfo::parse_torrent(as_bytes(bencode(root)), err));
}

TEST(metainfo_v2_and_hybrid) {
    u32 plen = 32768;
    std::string a = make_content(100000, 3), b = make_content(5000, 4);
    std::vector<Hash32> layer_a, layer_b;
    Hash32 ra = ref_root(a, plen, &layer_a);
    Hash32 rb = ref_root(b, plen, nullptr);

    auto file_node = [](u64 len, const Hash32& root) {
        BValue leaf = BValue::make_dict();
        leaf.set("length", len);
        leaf.set("pieces root", root.view());
        BValue node = BValue::make_dict();
        node.set("", std::move(leaf));
        return node;
    };
    BValue tree = BValue::make_dict();
    tree.set("a.bin", file_node(a.size(), ra));
    BValue sub = BValue::make_dict();
    sub.set("b.bin", file_node(b.size(), rb));
    tree.set("sub", std::move(sub));

    BValue info = BValue::make_dict();
    info.set("name", "v2test");
    info.set("piece length", plen);
    info.set("meta version", 2);
    info.set("file tree", tree);

    std::string layer_bytes;
    for (auto& h : layer_a) layer_bytes.append(h.view());
    BValue layers = BValue::make_dict();
    layers.set(ra.view(), layer_bytes);
    BValue root = BValue::make_dict();
    root.set("info", info);
    root.set("piece layers", layers);

    Error err;
    auto t = TorrentInfo::parse_torrent(as_bytes(bencode(root)), err);
    REQUIRE(t);
    CHECK(t->is_v2());
    CHECK(!t->is_v1());
    // a.bin (100000) + pad to 131072 + b.bin (5000)
    REQUIRE(t->files().size() == 3);
    CHECK(t->files()[1].pad);
    CHECK_EQ(t->files()[2].offset, u64(131072));
    CHECK_EQ(t->files()[2].path, std::string("v2test/sub/b.bin"));
    CHECK_EQ(t->num_pieces(), u32(5));
    CHECK(t->has_all_piece_layers());
    CHECK(t->piece_layer(0) != nullptr);

    // Corrupt piece layer is rejected.
    std::string bad = layer_bytes;
    bad[5] ^= 1;
    layers.set(ra.view(), bad);
    root.set("piece layers", layers);
    CHECK(!TorrentInfo::parse_torrent(as_bytes(bencode(root)), err));

    // Hybrid: add matching v1 data with a pad file.
    BValue hinfo = info;
    BValue files = BValue::make_list();
    auto v1file = [](const std::vector<std::string>& path, u64 len, bool pad) {
        BValue f = BValue::make_dict();
        f.set("length", len);
        BValue p = BValue::make_list();
        for (auto& c : path) p.push(c);
        f.set("path", std::move(p));
        if (pad) f.set("attr", "p");
        return f;
    };
    files.push(v1file({"a.bin"}, a.size(), false));
    files.push(v1file({".pad", "31072"}, 31072, true));
    files.push(v1file({"sub", "b.bin"}, b.size(), false));
    hinfo.set("files", std::move(files));
    std::string linear = a + std::string(31072, '\0') + b;
    hinfo.set("pieces", v1_pieces(linear, plen));
    BValue hroot = BValue::make_dict();
    hroot.set("info", hinfo);
    layers.set(ra.view(), layer_bytes);
    hroot.set("piece layers", layers);
    auto h = TorrentInfo::parse_torrent(as_bytes(bencode(hroot)), err);
    REQUIRE(h);
    CHECK(h->is_hybrid());
    CHECK(h->files()[0].pieces_root == ra);
    CHECK(h->files()[2].pieces_root == rb);

    // Hybrid with mismatched sizes is rejected.
    BValue bad_files = BValue::make_list();
    bad_files.push(v1file({"a.bin"}, a.size() + 1, false));
    bad_files.push(v1file({"sub", "b.bin"}, b.size(), false));
    hinfo.set("files", std::move(bad_files));
    hinfo.set("pieces", v1_pieces(a + "x" + b, plen));
    hroot.set("info", hinfo);
    CHECK(!TorrentInfo::parse_torrent(as_bytes(bencode(hroot)), err));
}

TEST(magnet_parse) {
    auto m = MagnetLink::parse(
        "magnet:?xt=urn:btih:08ada5a7a6183aae1e09d831df6748d566095a10&dn=Sintel&tr=udp%3A%2F%2Fexplodie.org%3A6969"
        "&tr=udp%3A%2F%2Fexplodie.org%3A6969&ws=https%3A%2F%2Fwebtorrent.io%2Ftorrents%2F&so=0,2-4&x.pe=1.2.3.4:5");
    REQUIRE(m);
    CHECK_EQ(m->hashes.v1->hex(), std::string("08ada5a7a6183aae1e09d831df6748d566095a10"));
    CHECK_EQ(m->name, std::string("Sintel"));
    CHECK_EQ(m->trackers.size(), size_t(1));
    CHECK_EQ(m->web_seeds.size(), size_t(1));
    CHECK_EQ(m->select_only.size(), size_t(4));
    CHECK_EQ(m->peers.size(), size_t(1));
    auto again = MagnetLink::parse(m->to_string());
    REQUIRE(again);
    CHECK(again->hashes == m->hashes);
    CHECK_EQ(again->trackers, m->trackers);

    auto b32 = MagnetLink::parse("magnet:?xt=urn:btih:BCW2LJ5GDA5K4HQJ3AY56Z2I2VTASWQQ");
    REQUIRE(b32);
    CHECK_EQ(b32->hashes.v1->hex(), std::string("08ada5a7a6183aae1e09d831df6748d566095a10"));

    auto v2 = MagnetLink::parse("magnet:?xt=urn:btmh:1220caf1e1c30e81cb361b9ee167c4aa64228a7fa4fa9f6105232b28ad099f3a302e");
    REQUIRE(v2);
    CHECK(v2->hashes.has_v2());
    CHECK(!v2->hashes.has_v1());

    CHECK(!MagnetLink::parse("magnet:?dn=nohash"));
    CHECK(looks_like_magnet("08ada5a7a6183aae1e09d831df6748d566095a10"));
    CHECK(!looks_like_magnet("hello"));
}
