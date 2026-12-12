#include "engine/metainfo.hpp"

#include <algorithm>
#include <functional>
#include <set>

#include "base/encoding.hpp"
#include "base/fs.hpp"
#include "base/strings.hpp"
#include "crypto/sha1.hpp"
#include "crypto/sha256.hpp"

namespace mn::engine {

namespace {

constexpr u32 kMaxPieceLength = 512u << 20;

bool is_pow2(u64 v) { return v && !(v & (v - 1)); }

// Sanitizes one path component from a torrent. Returns empty for components
// that should be dropped ("" and ".").
std::string clean_component(std::string_view raw) {
    std::string s = utf8_sanitize(raw);
    if (s.empty() || s == ".") return {};
    return fs::sanitize_component(s);
}

// Merkle helpers (BEP 52): leaves are SHA-256 of 16 KiB blocks, padded with
// zero hashes to a power of two.
Hash32 hash_pair(const Hash32& a, const Hash32& b) {
    crypto::Sha256 h;
    h.update(a.span());
    h.update(b.span());
    return h.finish();
}

// Root of a perfect subtree with `leaves` zero leaves.
Hash32 zero_subtree(u64 leaves) {
    Hash32 h{};
    while (leaves > 1) {
        h = hash_pair(h, h);
        leaves /= 2;
    }
    return h;
}

Hash32 merkle_root(std::vector<Hash32> layer, const Hash32& pad) {
    if (layer.empty()) return {};
    size_t n = 1;
    while (n < layer.size()) n *= 2;
    layer.resize(n, pad);
    Hash32 level_pad = pad;
    while (layer.size() > 1) {
        std::vector<Hash32> next(layer.size() / 2);
        for (size_t i = 0; i < next.size(); ++i) next[i] = hash_pair(layer[2 * i], layer[2 * i + 1]);
        layer.swap(next);
        level_pad = hash_pair(level_pad, level_pad);
    }
    return layer[0];
}

const std::string* utf8_or_plain(const BValue& d, std::string_view key, std::string_view utf8_key) {
    if (const std::string* s = d.get_string(utf8_key)) return s;
    return d.get_string(key);
}

}  // namespace

u32 TorrentInfo::piece_size(u32 piece) const {
    if (piece + 1 < num_pieces_) return piece_length_;
    if (piece >= num_pieces_) return 0;
    u64 rem = total_size_ - static_cast<u64>(piece) * piece_length_;
    return static_cast<u32>(rem);
}

size_t TorrentInfo::num_real_files() const {
    return static_cast<size_t>(std::count_if(files_.begin(), files_.end(), [](const FileInfo& f) { return !f.pad; }));
}

Hash20 TorrentInfo::piece_hash_v1(u32 piece) const {
    if (static_cast<size_t>(piece) * 20 + 20 > v1_pieces_.size()) return {};
    return Hash20::from_span(as_bytes(v1_pieces_).subspan(static_cast<size_t>(piece) * 20, 20));
}

const std::vector<Hash32>* TorrentInfo::piece_layer(size_t file_index) const {
    if (file_index >= piece_layers_.size() || piece_layers_[file_index].empty()) return nullptr;
    return &piece_layers_[file_index];
}

u32 TorrentInfo::file_first_piece(size_t file_index) const {
    if (file_index >= files_.size()) return 0;
    return static_cast<u32>(files_[file_index].offset / piece_length_);
}

bool TorrentInfo::has_all_piece_layers() const {
    if (!is_v2()) return true;
    for (size_t i = 0; i < files_.size(); ++i) {
        const auto& f = files_[i];
        if (f.pad || f.size <= piece_length_) continue;
        if (i >= piece_layers_.size() || piece_layers_[i].empty()) return false;
    }
    return true;
}

bool TorrentInfo::set_piece_layer(size_t file_index, std::vector<Hash32> layer) {
    if (file_index >= files_.size()) return false;
    const FileInfo& f = files_[file_index];
    if (f.pad || f.pieces_root.is_zero() || f.size <= piece_length_) return false;
    u64 expected = (f.size + piece_length_ - 1) / piece_length_;
    if (layer.size() != expected) return false;
    Hash32 pad = zero_subtree(piece_length_ / kBlockSize);
    if (merkle_root(layer, pad) != f.pieces_root) return false;
    if (piece_layers_.size() < files_.size()) piece_layers_.resize(files_.size());
    piece_layers_[file_index] = std::move(layer);
    return true;
}

bool TorrentInfo::set_verified_piece_layer(size_t file_index, std::vector<Hash32> layer) {
    if (file_index >= files_.size()) return false;
    const FileInfo& f = files_[file_index];
    if (f.pad || f.pieces_root.is_zero() || f.size <= piece_length_) return false;
    if (layer.size() != (f.size + piece_length_ - 1) / piece_length_) return false;
    if (piece_layers_.size() < files_.size()) piece_layers_.resize(files_.size());
    piece_layers_[file_index] = std::move(layer);
    return true;
}

bool TorrentInfo::parse_v1_files(const BValue& info, Error& err) {
    const BValue::List* list = info.get_list("files");
    if (!list) {
        // Single-file torrent.
        auto len = info.get_int("length");
        if (!len || *len < 0) {
            err = Error(Errc::protocol_error, "info dictionary has neither 'files' nor a valid 'length'");
            return false;
        }
        FileInfo f;
        f.path = clean_component(name_);
        if (f.path.empty()) f.path = "file";
        f.size = static_cast<u64>(*len);
        if (const std::string* attr = info.get_string("attr")) {
            f.executable = attr->find('x') != std::string::npos;
            f.hidden = attr->find('h') != std::string::npos;
        }
        files_.push_back(std::move(f));
        return true;
    }
    if (list->size() > kMaxFiles) {
        err = Error(Errc::too_large, "too many files");
        return false;
    }
    std::string root = clean_component(name_);
    if (root.empty()) root = "torrent";
    std::set<std::string> seen;
    for (const BValue& fv : *list) {
        if (!fv.is_dict()) {
            err = Error(Errc::protocol_error, "file entry is not a dictionary");
            return false;
        }
        auto len = fv.get_int("length");
        if (!len || *len < 0) {
            err = Error(Errc::protocol_error, "file entry without valid length");
            return false;
        }
        const BValue::List* parts = fv.get_list("path.utf-8");
        if (!parts) parts = fv.get_list("path");
        if (!parts || parts->empty()) {
            err = Error(Errc::protocol_error, "file entry without path");
            return false;
        }
        FileInfo f;
        f.size = static_cast<u64>(*len);
        if (const std::string* attr = fv.get_string("attr")) {
            f.pad = attr->find('p') != std::string::npos;
            f.executable = attr->find('x') != std::string::npos;
            f.hidden = attr->find('h') != std::string::npos;
            if (attr->find('l') != std::string::npos) {
                if (const BValue::List* sl = fv.get_list("symlink path")) {
                    std::string target;
                    for (const auto& c : *sl)
                        if (c.is_string()) target += (target.empty() ? "" : "/") + clean_component(c.as_string());
                    f.symlink_target = target;
                }
            }
        }
        // BEP 47 also identifies legacy pad files by path ".pad/<n>" or "_____padding_file".
        std::string path = root;
        for (const BValue& c : *parts) {
            if (!c.is_string()) {
                err = Error(Errc::protocol_error, "path component is not a string");
                return false;
            }
            std::string comp = clean_component(c.as_string());
            if (comp.empty()) continue;
            path += "/";
            path += comp;
        }
        if (!f.pad && (path.find("/.pad/") != std::string::npos ||
                       path.find("_____padding_file_") != std::string::npos))
            f.pad = true;
        if (path == root) path += "/file";
        if (!f.pad) {
            // De-duplicate paths that collide after sanitization.
            std::string candidate = path;
            for (int n = 1; seen.count(to_lower(candidate)); ++n) candidate = path + "." + std::to_string(n);
            seen.insert(to_lower(candidate));
            path = candidate;
        }
        f.path = std::move(path);
        files_.push_back(std::move(f));
    }
    if (files_.empty()) {
        err = Error(Errc::protocol_error, "torrent has no files");
        return false;
    }
    return true;
}

bool TorrentInfo::parse_v2_tree(const BValue& info, Error& err) {
    const BValue* tree = info.get_dict("file tree");
    if (!tree) {
        err = Error(Errc::protocol_error, "v2 torrent without 'file tree'");
        return false;
    }
    struct V2File {
        std::string path;
        u64 size;
        Hash32 root;
        std::string attr;
    };
    std::vector<V2File> out;
    // In-order DFS over raw (byte-sorted) keys: this order defines piece indices.
    std::function<bool(const BValue&, const std::string&, int)> walk = [&](const BValue& node,
                                                                          const std::string& prefix,
                                                                          int depth) -> bool {
        if (depth > 64) {
            err = Error(Errc::protocol_error, "file tree too deep");
            return false;
        }
        for (const auto& [key, child] : node.as_dict()) {
            if (key.empty()) continue;
            if (!child.is_dict()) {
                err = Error(Errc::protocol_error, "file tree node is not a dictionary");
                return false;
            }
            std::string comp = clean_component(key);
            if (comp.empty()) comp = "_";
            std::string path = prefix.empty() ? comp : prefix + "/" + comp;
            if (const BValue* leaf = child.get_dict("")) {
                auto len = leaf->get_int("length");
                if (!len || *len < 0) {
                    err = Error(Errc::protocol_error, "v2 file without length");
                    return false;
                }
                V2File f{path, static_cast<u64>(*len), {}, {}};
                if (const std::string* r = leaf->get_string("pieces root")) {
                    if (r->size() != 32) {
                        err = Error(Errc::protocol_error, "bad pieces root");
                        return false;
                    }
                    f.root = Hash32::from_span(as_bytes(*r));
                } else if (f.size > 0) {
                    err = Error(Errc::protocol_error, "non-empty v2 file without pieces root");
                    return false;
                }
                if (const std::string* a = leaf->get_string("attr")) f.attr = *a;
                out.push_back(std::move(f));
                if (out.size() > kMaxFiles) {
                    err = Error(Errc::too_large, "too many files");
                    return false;
                }
            } else if (!walk(child, path, depth + 1)) {
                return false;
            }
        }
        return true;
    };
    if (!walk(*tree, "", 0)) return false;
    if (out.empty()) {
        err = Error(Errc::protocol_error, "v2 file tree is empty");
        return false;
    }

    std::string root = clean_component(name_);
    if (root.empty()) root = "torrent";
    bool multi = out.size() > 1 || out[0].path.find('/') != std::string::npos;

    if (is_v1()) {
        // Hybrid: the v1 file list (with pad files) defines the layout; it must
        // describe exactly the same files in the same order.
        size_t k = 0;
        for (auto& f : files_) {
            if (f.pad) continue;
            if (k >= out.size() || out[k].size != f.size) {
                err = Error(Errc::protocol_error, "hybrid torrent: v1 and v2 file lists differ");
                return false;
            }
            f.pieces_root = out[k].root;
            ++k;
        }
        if (k != out.size()) {
            err = Error(Errc::protocol_error, "hybrid torrent: v1 and v2 file lists differ");
            return false;
        }
        // Each v2 file must start on a piece boundary in the v1 layout.
        u64 off = 0;
        for (auto& f : files_) {
            f.offset = off;
            if (!f.pad && f.size > 0 && off % piece_length_ != 0) {
                err = Error(Errc::protocol_error, "hybrid torrent: files are not piece aligned");
                return false;
            }
            off += f.size;
        }
        return true;
    }

    // v2-only: build the layout with implicit padding between files.
    files_.clear();
    u64 off = 0;
    for (size_t i = 0; i < out.size(); ++i) {
        auto& v = out[i];
        FileInfo f;
        f.path = multi ? root + "/" + v.path : v.path;
        f.size = v.size;
        f.pieces_root = v.root;
        f.executable = v.attr.find('x') != std::string::npos;
        f.hidden = v.attr.find('h') != std::string::npos;
        f.offset = off;
        off += f.size;
        files_.push_back(std::move(f));
        bool last = i + 1 == out.size();
        if (!last && off % piece_length_ != 0) {
            u64 padlen = piece_length_ - off % piece_length_;
            FileInfo pad;
            pad.path = ".pad/" + std::to_string(padlen);
            pad.size = padlen;
            pad.pad = true;
            pad.offset = off;
            off += padlen;
            files_.push_back(std::move(pad));
        }
    }
    return true;
}

bool TorrentInfo::parse_info(const BValue& info, Error& err) {
    if (!info.is_dict()) {
        err = Error(Errc::protocol_error, "info is not a dictionary");
        return false;
    }
    const std::string* name = utf8_or_plain(info, "name", "name.utf-8");
    name_ = name ? utf8_sanitize(*name) : std::string();
    if (name_.empty()) name_ = hashes_.id().hex();

    auto pl = info.get_int("piece length");
    if (!pl || *pl <= 0 || *pl > kMaxPieceLength) {
        err = Error(Errc::protocol_error, "invalid piece length");
        return false;
    }
    piece_length_ = static_cast<u32>(*pl);
    private_ = info.get_int("private").value_or(0) == 1;
    source_ = info.get_string("source") ? utf8_sanitize(*info.get_string("source")) : "";

    bool has_v1 = info.find("pieces") != nullptr;
    auto meta_version = info.get_int("meta version");
    bool has_v2 = meta_version && *meta_version == 2 && info.find("file tree") != nullptr;
    if (!has_v1 && !has_v2) {
        err = Error(Errc::protocol_error, "info dictionary has no v1 'pieces' and no v2 'file tree'");
        return false;
    }
    if (has_v2 && (!is_pow2(piece_length_) || piece_length_ < kBlockSize)) {
        err = Error(Errc::protocol_error, "v2 piece length must be a power of two >= 16 KiB");
        return false;
    }
    if (!has_v1) hashes_.v1.reset();
    if (!has_v2) hashes_.v2.reset();

    if (has_v1) {
        const std::string* pieces = info.get_string("pieces");
        if (!pieces || pieces->size() % 20) {
            err = Error(Errc::protocol_error, "'pieces' is not a multiple of 20 bytes");
            return false;
        }
        v1_pieces_ = *pieces;
        if (!parse_v1_files(info, err)) return false;
    }
    if (has_v2 && !parse_v2_tree(info, err)) return false;

    // Offsets and totals.
    u64 off = 0;
    content_size_ = 0;
    for (auto& f : files_) {
        f.offset = off;
        if (f.size > (u64(1) << 52) || off + f.size < off) {
            err = Error(Errc::too_large, "torrent is too large");
            return false;
        }
        off += f.size;
        if (!f.pad) content_size_ += f.size;
    }
    total_size_ = off;
    if (total_size_ == 0) {
        err = Error(Errc::protocol_error, "torrent has no data");
        return false;
    }
    u64 np = (total_size_ + piece_length_ - 1) / piece_length_;
    if (np > 0xFFFFFFF0u) {
        err = Error(Errc::too_large, "too many pieces");
        return false;
    }
    num_pieces_ = static_cast<u32>(np);
    if (has_v1 && v1_pieces_.size() != static_cast<size_t>(num_pieces_) * 20) {
        err = Error(Errc::protocol_error, "piece hash count does not match total size");
        return false;
    }
    piece_layers_.assign(files_.size(), {});
    return true;
}

void TorrentInfo::parse_outer(const BValue& root) {
    // announce-list (BEP 12) takes precedence over announce.
    std::set<std::string> seen;
    if (const BValue::List* tiers = root.get_list("announce-list")) {
        int tier = 0;
        for (const BValue& t : *tiers) {
            if (!t.is_list()) continue;
            bool any = false;
            for (const BValue& u : t.as_list()) {
                if (!u.is_string()) continue;
                std::string url(trim(u.as_string()));
                if (url.empty() || !seen.insert(url).second) continue;
                trackers_.push_back({url, tier});
                any = true;
            }
            if (any) ++tier;
        }
    }
    if (const std::string* a = root.get_string("announce")) {
        std::string url(trim(*a));
        if (!url.empty() && seen.insert(url).second) trackers_.insert(trackers_.begin(), {url, 0});
    }
    if (const BValue* ul = root.find("url-list")) {
        if (ul->is_string() && !ul->as_string().empty()) web_seeds_.push_back(ul->as_string());
        else if (ul->is_list())
            for (const auto& u : ul->as_list())
                if (u.is_string() && !u.as_string().empty()) web_seeds_.push_back(u.as_string());
    }
    if (const std::string* c = utf8_or_plain(root, "comment", "comment.utf-8")) comment_ = utf8_sanitize(*c);
    if (const std::string* c = root.get_string("created by")) created_by_ = utf8_sanitize(*c);
    creation_date_ = root.get_int("creation date").value_or(0);
}

bool TorrentInfo::load_piece_layers(const BValue& layers, Error& err) {
    if (!layers.is_dict()) return true;
    for (size_t i = 0; i < files_.size(); ++i) {
        const auto& f = files_[i];
        if (f.pad || f.size <= piece_length_ || f.pieces_root.is_zero()) continue;
        const BValue* v = layers.find(f.pieces_root.view());
        if (!v || !v->is_string()) continue;  // can be fetched from peers later
        const std::string& s = v->as_string();
        if (s.size() % 32) {
            err = Error(Errc::protocol_error, "piece layer is not a multiple of 32 bytes");
            return false;
        }
        std::vector<Hash32> layer(s.size() / 32);
        for (size_t k = 0; k < layer.size(); ++k) layer[k] = Hash32::from_span(as_bytes(s).subspan(k * 32, 32));
        if (!set_piece_layer(i, std::move(layer))) {
            err = Error(Errc::hash_mismatch, "piece layer does not match the file's pieces root: " + f.path);
            return false;
        }
    }
    return true;
}

std::shared_ptr<TorrentInfo> TorrentInfo::parse_info_dict(ByteSpan info, Error& err) {
    if (info.size() > kMaxInfoDictSize) {
        err = Error(Errc::too_large, "info dictionary too large");
        return nullptr;
    }
    BValue v;
    std::string perr;
    if (!bdecode(info, v, &perr)) {
        err = Error(Errc::protocol_error, "invalid info dictionary: " + perr);
        return nullptr;
    }
    auto t = std::make_shared<TorrentInfo>();
    t->info_bytes_ = to_string(info);
    t->hashes_.v1 = crypto::sha1(info);
    t->hashes_.v2 = crypto::sha256(info);
    if (!t->parse_info(v, err)) return nullptr;
    return t;
}

std::shared_ptr<TorrentInfo> TorrentInfo::parse_torrent(ByteSpan data, Error& err) {
    if (data.size() > kMaxTorrentFileSize) {
        err = Error(Errc::too_large, "torrent file is larger than 64 MiB");
        return nullptr;
    }
    BValue root;
    std::string perr;
    BDecodeOptions opts;
    opts.allow_trailing = true;  // some generators append garbage/newlines
    size_t used = 0;
    if (!bdecode(data, root, &perr, &used, opts) || !root.is_dict()) {
        err = Error(Errc::protocol_error, perr.empty() ? "not a torrent file" : "not a torrent file: " + perr);
        return nullptr;
    }
    const BValue* info = root.find("info");
    if (!info || !info->is_dict()) {
        err = Error(Errc::protocol_error, "torrent file has no info dictionary");
        return nullptr;
    }
    ByteSpan info_raw = data.subspan(info->raw_begin, info->raw_end - info->raw_begin);
    auto t = parse_info_dict(info_raw, err);
    if (!t) return nullptr;
    t->parse_outer(root);
    if (t->is_v2()) {
        if (const BValue* layers = root.find("piece layers")) {
            if (!t->load_piece_layers(*layers, err)) return nullptr;
        }
    }
    return t;
}

std::string TorrentInfo::to_torrent_file() const {
    // Splice the original info bytes to keep the info-hash stable.
    BValue outer = BValue::make_dict();
    if (!trackers_.empty()) {
        outer.set("announce", trackers_.front().url);
        BValue tiers = BValue::make_list();
        int cur = -1;
        for (const auto& t : trackers_) {
            if (t.tier != cur) {
                tiers.push(BValue::make_list());
                cur = t.tier;
            }
            tiers.as_list().back().push(t.url);
        }
        outer.set("announce-list", std::move(tiers));
    }
    if (!comment_.empty()) outer.set("comment", comment_);
    if (!created_by_.empty()) outer.set("created by", created_by_);
    if (creation_date_) outer.set("creation date", creation_date_);
    if (!web_seeds_.empty()) {
        BValue ul = BValue::make_list();
        for (const auto& w : web_seeds_) ul.push(w);
        outer.set("url-list", std::move(ul));
    }
    if (is_v2()) {
        BValue layers = BValue::make_dict();
        for (size_t i = 0; i < files_.size(); ++i) {
            if (i >= piece_layers_.size() || piece_layers_[i].empty()) continue;
            std::string s;
            for (const auto& h : piece_layers_[i]) s.append(h.view());
            layers.set(files_[i].pieces_root.view(), std::move(s));
        }
        if (!layers.as_dict().empty()) outer.set("piece layers", std::move(layers));
    }
    // Encode with a placeholder and splice the raw info dict in key order.
    outer.set("info", BValue(std::string("\x01PLACEHOLDER\x01")));
    std::string enc = bencode(outer);
    std::string needle = "4:info13:\x01PLACEHOLDER\x01";
    auto pos = enc.find(needle);
    if (pos != std::string::npos) enc.replace(pos + 6, needle.size() - 6, info_bytes_);
    return enc;
}

}  // namespace mn::engine
