#include "engine/creator.hpp"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <map>
#include <mutex>
#include <thread>

#include "base/bencode.hpp"
#include "base/fs.hpp"
#include "base/strings.hpp"
#include "base/thread_pool.hpp"
#include "crypto/sha1.hpp"
#include "crypto/sha256.hpp"
#include "engine/magnet.hpp"
#include "engine/metainfo.hpp"

namespace mn::engine {

namespace {

struct SrcFile {
    std::string abs;                     // absolute path on disk
    std::vector<std::string> rel;        // components relative to the torrent root
    u64 size = 0;
    bool executable = false;
};

Hash32 h2(const Hash32& a, const Hash32& b) {
    crypto::Sha256 h;
    h.update(a.span());
    h.update(b.span());
    return h.finish();
}

// Root of a tree over `leaves` padded with zero hashes to `width` (power of two).
Hash32 tree_root(std::vector<Hash32> level, size_t width, Hash32 pad = {}) {
    if (level.empty()) return {};
    level.resize(width, pad);
    while (level.size() > 1) {
        std::vector<Hash32> next(level.size() / 2);
        for (size_t i = 0; i < next.size(); ++i) next[i] = h2(level[2 * i], level[2 * i + 1]);
        level.swap(next);
        pad = h2(pad, pad);
    }
    return level[0];
}

size_t next_pow2(size_t n) {
    size_t p = 1;
    while (p < n) p *= 2;
    return p;
}

bool hidden_name(const std::string& n) { return !n.empty() && n[0] == '.'; }

Error collect(const CreateOptions& o, std::vector<SrcFile>& files, std::string& name, bool& single) {
    namespace sfs = std::filesystem;
    std::error_code ec;
    sfs::path root = fs::to_path(o.source_path);
    auto st = sfs::status(root, ec);
    if (ec || !sfs::exists(st)) return Error(Errc::file_not_found, o.source_path);
    name = fs::to_utf8(root.filename());
    if (name.empty()) name = fs::to_utf8(root.parent_path().filename());
    if (sfs::is_regular_file(st)) {
        single = true;
        SrcFile f;
        f.abs = o.source_path;
        f.rel = {name};
        f.size = static_cast<u64>(sfs::file_size(root, ec));
        files.push_back(std::move(f));
        return {};
    }
    single = false;
    for (auto it = sfs::recursive_directory_iterator(root, sfs::directory_options::skip_permission_denied, ec);
         it != sfs::recursive_directory_iterator(); it.increment(ec)) {
        if (ec) return Error(Errc::io_error, ec.value(), ec.message());
        const auto& p = it->path();
        std::string fname = fs::to_utf8(p.filename());
        if (!o.include_hidden && hidden_name(fname)) {
            if (it->is_directory(ec)) it.disable_recursion_pending();
            continue;
        }
        if (!it->is_regular_file(ec)) continue;
        SrcFile f;
        f.abs = fs::to_utf8(p);
        for (const auto& part : sfs::relative(p, root, ec)) f.rel.push_back(fs::to_utf8(part));
        f.size = static_cast<u64>(it->file_size(ec));
        files.push_back(std::move(f));
    }
    // BEP 52 requires the file tree order; using byte order of path components
    // gives the same order for v1 so hybrid layouts line up.
    std::sort(files.begin(), files.end(), [](const SrcFile& a, const SrcFile& b) { return a.rel < b.rel; });
    if (files.empty()) return Error(Errc::not_found, "folder contains no files");
    return {};
}

}  // namespace

u32 auto_piece_length(u64 total) {
    u64 target = total / 1500;
    u32 pl = 16 * 1024;
    while (pl < target && pl < 16u * 1024 * 1024) pl *= 2;
    return pl;
}

Error create_torrent(const CreateOptions& o, CreateResult& out, const std::function<bool(const CreateProgress&)>& progress) {
    std::vector<SrcFile> files;
    std::string name;
    bool single = false;
    if (Error e = collect(o, files, name, single)) return e;

    u64 total = 0;
    for (const auto& f : files) total += f.size;
    if (total == 0) return Error(Errc::invalid_argument, "all files are empty");
    u32 plen = o.piece_length ? o.piece_length : auto_piece_length(total);
    bool want_v1 = o.version != TorrentVersion::v2;
    bool want_v2 = o.version != TorrentVersion::v1;
    if (want_v2 && (plen < 16384 || (plen & (plen - 1)))) return Error(Errc::invalid_argument, "v2 piece length must be a power of two >= 16 KiB");
    bool aligned = want_v2;  // hybrid/v2: every file starts on a piece boundary

    // Linear layout (v1 view) including pad files when aligned.
    struct Seg {
        int file;   // -1 = padding
        u64 size;
    };
    std::vector<Seg> segs;
    u64 linear = 0;
    for (size_t i = 0; i < files.size(); ++i) {
        if (files[i].size == 0) {
            segs.push_back({static_cast<int>(i), 0});
            continue;
        }
        if (aligned && linear % plen) {
            u64 pad = plen - linear % plen;
            segs.push_back({-1, pad});
            linear += pad;
        }
        segs.push_back({static_cast<int>(i), files[i].size});
        linear += files[i].size;
    }
    u32 num_pieces = static_cast<u32>((linear + plen - 1) / plen);

    unsigned threads = o.threads ? o.threads : std::max(1u, std::thread::hardware_concurrency());
    ThreadPool pool(std::min(threads, 16u), "mkTorrent");
    std::mutex mu;
    std::condition_variable cv;
    size_t in_flight = 0;
    std::string v1_hashes(static_cast<size_t>(num_pieces) * 20, '\0');
    // v2: leaf hashes per file.
    std::vector<std::vector<Hash32>> leaves(files.size());
    for (size_t i = 0; i < files.size(); ++i) leaves[i].resize((files[i].size + kBlockSize - 1) / kBlockSize);
    std::atomic<bool> cancelled{false};
    CreateProgress prog;
    prog.bytes_total = total;
    Error io_err;

    // Read the linear stream piece by piece; hash on the pool.
    Bytes piece;
    piece.reserve(plen);
    u32 piece_index = 0;
    struct BlockRef {
        size_t file;
        size_t block;
        size_t off_in_piece;
        size_t len;
    };
    std::vector<BlockRef> piece_blocks;

    auto submit_piece = [&](bool final_piece) {
        if (piece.empty() && !final_piece) return;
        {
            std::unique_lock lk(mu);
            cv.wait(lk, [&] { return in_flight < threads * 2; });
            ++in_flight;
        }
        auto data = std::make_shared<Bytes>(std::move(piece));
        auto blocks = std::make_shared<std::vector<BlockRef>>(std::move(piece_blocks));
        u32 idx = piece_index++;
        pool.submit([&, data, blocks, idx] {
            if (want_v1) {
                Hash20 h = crypto::sha1(ByteSpan(*data));
                std::memcpy(v1_hashes.data() + static_cast<size_t>(idx) * 20, h.data(), 20);
            }
            if (want_v2)
                for (const auto& b : *blocks)
                    leaves[b.file][b.block] = crypto::sha256(ByteSpan(*data).subspan(b.off_in_piece, b.len));
            std::lock_guard lk(mu);
            --in_flight;
            cv.notify_all();
        });
        piece = Bytes();
        piece.reserve(plen);
        piece_blocks.clear();
    };

    for (const auto& s : segs) {
        if (cancelled) break;
        if (s.file < 0) {
            piece.insert(piece.end(), static_cast<size_t>(s.size), 0);
            if (piece.size() >= plen) submit_piece(false);
            continue;
        }
        const SrcFile& f = files[static_cast<size_t>(s.file)];
        if (f.size == 0) continue;
        prog.current_file = join(f.rel, "/");
        FILE* fp = fs::open_file(f.abs, "rb");
        if (!fp) {
            io_err = Error::from_native(Error::last_native(), "open " + f.abs);
            break;
        }
        u64 remaining = f.size;
        u64 file_off = 0;
        while (remaining > 0) {
            size_t want = static_cast<size_t>(std::min<u64>(remaining, plen - piece.size()));
            size_t start = piece.size();
            piece.resize(start + want);
            size_t got = std::fread(piece.data() + start, 1, want, fp);
            if (got != want) {
                io_err = Error(Errc::io_error, "short read: " + f.abs + " (file changed while hashing?)");
                break;
            }
            if (want_v2) {
                // Blocks of this file contained in [start, start+want).
                u64 pos = file_off;
                while (pos < file_off + want) {
                    size_t block = static_cast<size_t>(pos / kBlockSize);
                    u64 bend = std::min<u64>((static_cast<u64>(block) + 1) * kBlockSize, f.size);
                    // Blocks never straddle pieces because files are piece aligned and plen % 16 KiB == 0.
                    piece_blocks.push_back({static_cast<size_t>(s.file), block, start + static_cast<size_t>(pos - file_off),
                                            static_cast<size_t>(bend - pos)});
                    pos = bend;
                }
            }
            remaining -= want;
            file_off += want;
            prog.bytes_done += want;
            if (piece.size() >= plen) submit_piece(false);
            if (progress && !progress(prog)) {
                cancelled = true;
                break;
            }
        }
        std::fclose(fp);
        if (io_err) break;
    }
    if (!io_err && !cancelled && !piece.empty()) submit_piece(true);
    {
        std::unique_lock lk(mu);
        cv.wait(lk, [&] { return in_flight == 0; });
    }
    if (cancelled) return Error(Errc::aborted, "cancelled");
    if (io_err) return io_err;

    // Build the info dictionary.
    BValue info = BValue::make_dict();
    info.set("name", name);
    info.set("piece length", plen);
    if (o.is_private) info.set("private", 1);
    if (!o.source.empty()) info.set("source", o.source);
    BValue layers = BValue::make_dict();
    if (want_v2) {
        info.set("meta version", 2);
        BValue tree = BValue::make_dict();
        u32 per_piece = plen / kBlockSize;
        for (size_t i = 0; i < files.size(); ++i) {
            const auto& f = files[i];
            BValue leaf = BValue::make_dict();
            leaf.set("length", f.size);
            if (f.size > 0) {
                const auto& lv = leaves[i];
                Hash32 root = tree_root(lv, next_pow2(lv.size()));
                leaf.set("pieces root", root.view());
                if (f.size > plen) {
                    std::string layer;
                    for (size_t p = 0; p < lv.size(); p += per_piece) {
                        std::vector<Hash32> sub(lv.begin() + static_cast<std::ptrdiff_t>(p),
                                                lv.begin() + static_cast<std::ptrdiff_t>(std::min(lv.size(), p + per_piece)));
                        layer.append(tree_root(std::move(sub), per_piece).view());
                    }
                    layers.set(root.view(), std::move(layer));
                }
            }
            BValue node = BValue::make_dict();
            node.set("", std::move(leaf));
            // Insert along the path.
            const auto& rel = single ? std::vector<std::string>{name} : f.rel;
            BValue* cur = &tree;
            for (size_t k = 0; k + 1 < rel.size(); ++k) {
                BValue& child = (*cur)[rel[k]];
                if (child.is_none()) child = BValue::make_dict();
                cur = &child;
            }
            cur->set(rel.back(), std::move(node));
        }
        info.set("file tree", std::move(tree));
    }
    if (want_v1) {
        if (single && !aligned) {
            info.set("length", files[0].size);
        } else if (single) {
            info.set("length", files[0].size);
        } else {
            BValue list = BValue::make_list();
            for (const auto& s : segs) {
                BValue fe = BValue::make_dict();
                fe.set("length", s.size);
                BValue path = BValue::make_list();
                if (s.file < 0) {
                    fe.set("attr", "p");
                    path.push(".pad");
                    path.push(std::to_string(s.size));
                } else {
                    for (const auto& c : files[static_cast<size_t>(s.file)].rel) path.push(c);
                }
                fe.set("path", std::move(path));
                list.push(std::move(fe));
            }
            info.set("files", std::move(list));
        }
        info.set("pieces", v1_hashes);
    }

    BValue root = BValue::make_dict();
    std::vector<std::string> flat;
    if (!o.tracker_tiers.empty()) {
        BValue tiers = BValue::make_list();
        for (const auto& tier : o.tracker_tiers) {
            BValue t = BValue::make_list();
            for (const auto& u : tier)
                if (!u.empty()) {
                    t.push(u);
                    flat.push_back(u);
                }
            if (!t.as_list().empty()) tiers.push(std::move(t));
        }
        if (!flat.empty()) {
            root.set("announce", flat.front());
            if (flat.size() > 1) root.set("announce-list", std::move(tiers));
        }
    }
    if (!o.web_seeds.empty()) {
        BValue ws = BValue::make_list();
        for (const auto& w : o.web_seeds) ws.push(w);
        root.set("url-list", std::move(ws));
    }
    if (!o.comment.empty()) root.set("comment", o.comment);
    if (!o.created_by.empty()) root.set("created by", o.created_by);
    if (o.creation_date) root.set("creation date", static_cast<i64>(std::time(nullptr)));
    root.set("info", std::move(info));
    if (want_v2 && !layers.as_dict().empty()) root.set("piece layers", std::move(layers));
    out.torrent = bencode(root);

    Error perr;
    auto parsed = TorrentInfo::parse_torrent(as_bytes(out.torrent), perr);
    if (!parsed) return Error(Errc::other, "internal error: created torrent does not parse: " + perr.message());
    if (parsed->info_hashes().v1) out.info_hash_v1 = parsed->info_hashes().v1->hex();
    if (parsed->info_hashes().v2) out.info_hash_v2 = parsed->info_hashes().v2->hex();
    MagnetLink m;
    m.hashes = parsed->info_hashes();
    m.name = name;
    m.trackers = flat;
    out.magnet = m.to_string();
    out.piece_length = plen;
    out.num_pieces = parsed->num_pieces();
    out.num_files = files.size();
    out.total_size = total;
    return {};
}

}  // namespace mn::engine
