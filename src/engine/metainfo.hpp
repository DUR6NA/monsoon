// Torrent metainfo: parsing .torrent files and info dictionaries for
// BitTorrent v1 (BEP 3), v2 (BEP 52) and hybrid torrents.
#pragma once

#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "base/bencode.hpp"
#include "base/error.hpp"
#include "base/hash.hpp"
#include "base/types.hpp"

namespace mn::engine {

struct FileInfo {
    std::string path;          // relative to the save path, '/'-separated, sanitized
    u64 size = 0;
    u64 offset = 0;            // byte offset in the torrent's linear address space
    bool pad = false;          // padding file (BEP 47): never stored on disk
    bool executable = false;
    bool hidden = false;
    std::string symlink_target;
    Hash32 pieces_root{};      // v2 merkle root (zero when absent)
    i64 mtime = 0;
};

struct TrackerTierEntry {
    std::string url;
    int tier = 0;
};

class TorrentInfo {
public:
    // Parses a complete .torrent file.
    static std::shared_ptr<TorrentInfo> parse_torrent(ByteSpan data, Error& err);
    // Parses a bare info dictionary (from ut_metadata). For v2 the piece layers
    // must be fetched separately (hash requests) and are initially absent.
    static std::shared_ptr<TorrentInfo> parse_info_dict(ByteSpan info, Error& err);

    const InfoHashes& info_hashes() const { return hashes_; }
    Hash20 id() const { return hashes_.id(); }
    bool is_v1() const { return hashes_.has_v1(); }
    bool is_v2() const { return hashes_.has_v2(); }
    bool is_hybrid() const { return is_v1() && is_v2(); }

    const std::string& name() const { return name_; }
    u32 piece_length() const { return piece_length_; }
    u64 total_size() const { return total_size_; }      // includes pad files
    u64 content_size() const { return content_size_; }  // excludes pad files
    u32 num_pieces() const { return num_pieces_; }
    u32 piece_size(u32 piece) const;
    const std::vector<FileInfo>& files() const { return files_; }
    size_t num_real_files() const;
    bool is_private() const { return private_; }

    // v1 piece hashes (empty for v2-only).
    Hash20 piece_hash_v1(u32 piece) const;
    // v2 piece layer hashes for a file (empty when the file fits in one piece or
    // when the layer is not yet known for magnet downloads).
    const std::vector<Hash32>* piece_layer(size_t file_index) const;
    bool has_all_piece_layers() const;
    // Installs a piece layer received from peers after verifying it hashes up to
    // the file's pieces root.
    bool set_piece_layer(size_t file_index, std::vector<Hash32> layer);
    // Installs a layer whose hashes were already proven against the pieces
    // root (assembled from verified BEP 52 "hashes" responses); only the
    // count is checked, so this costs no hashing.
    bool set_verified_piece_layer(size_t file_index, std::vector<Hash32> layer);
    // First global piece index of a (piece-aligned) file, for v2.
    u32 file_first_piece(size_t file_index) const;

    const std::vector<TrackerTierEntry>& trackers() const { return trackers_; }
    const std::vector<std::string>& web_seeds() const { return web_seeds_; }
    const std::string& comment() const { return comment_; }
    const std::string& created_by() const { return created_by_; }
    i64 creation_date() const { return creation_date_; }
    const std::string& source() const { return source_; }

    // Raw info dictionary bytes (served to peers via ut_metadata).
    const std::string& info_bytes() const { return info_bytes_; }
    // Re-serializes a complete .torrent (info + trackers + piece layers).
    std::string to_torrent_file() const;

private:
    bool parse_info(const BValue& info, Error& err);
    bool parse_v1_files(const BValue& info, Error& err);
    bool parse_v2_tree(const BValue& info, Error& err);
    void parse_outer(const BValue& root);
    bool load_piece_layers(const BValue& layers, Error& err);

    InfoHashes hashes_;
    std::string name_;
    u32 piece_length_ = 0;
    u64 total_size_ = 0;
    u64 content_size_ = 0;
    u32 num_pieces_ = 0;
    std::vector<FileInfo> files_;
    std::string v1_pieces_;  // concatenated 20-byte hashes
    std::vector<std::vector<Hash32>> piece_layers_;  // per file index
    bool private_ = false;
    std::vector<TrackerTierEntry> trackers_;
    std::vector<std::string> web_seeds_;
    std::string comment_, created_by_, source_;
    i64 creation_date_ = 0;
    std::string info_bytes_;
};

// Upper bounds applied while parsing hostile input.
inline constexpr size_t kMaxTorrentFileSize = 64u << 20;   // 64 MiB .torrent
inline constexpr size_t kMaxInfoDictSize = 32u << 20;      // ut_metadata cap
inline constexpr size_t kMaxFiles = 1'000'000;
inline constexpr u32 kBlockSize = 16 * 1024;

}  // namespace mn::engine
