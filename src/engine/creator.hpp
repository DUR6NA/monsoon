// Creating .torrent files from local files or folders: v1, v2 (BEP 52) or
// hybrid (the default: works with every client and enables v2 features).
#pragma once

#include <functional>
#include <string>
#include <vector>

#include "base/error.hpp"
#include "base/types.hpp"

namespace mn::engine {

enum class TorrentVersion : u8 { v1, v2, hybrid };

struct CreateOptions {
    std::string source_path;            // file or directory (UTF-8)
    TorrentVersion version = TorrentVersion::hybrid;
    u32 piece_length = 0;               // 0 = automatic
    bool is_private = false;
    std::vector<std::vector<std::string>> tracker_tiers;
    std::vector<std::string> web_seeds;
    std::string comment;
    std::string source;                 // "source" field (private tracker cross-seeding)
    std::string created_by = "Monsoon 0.1.0";
    bool include_hidden = false;
    bool creation_date = true;
    unsigned threads = 0;               // 0 = hardware concurrency
};

struct CreateProgress {
    u64 bytes_done = 0;
    u64 bytes_total = 0;
    std::string current_file;
};

struct CreateResult {
    std::string torrent;                // bencoded .torrent
    std::string info_hash_v1;           // hex, empty for v2-only
    std::string info_hash_v2;           // hex, empty for v1-only
    std::string magnet;
    u32 piece_length = 0;
    u32 num_pieces = 0;
    size_t num_files = 0;
    u64 total_size = 0;
};

// Picks a power-of-two piece size giving roughly 1000–2500 pieces, between
// 16 KiB and 16 MiB.
u32 auto_piece_length(u64 total_size);

// Synchronous; call from a worker thread. `progress` is called periodically and
// may return false to cancel (result: Errc::aborted).
Error create_torrent(const CreateOptions& opts, CreateResult& out,
                     const std::function<bool(const CreateProgress&)>& progress = {});

}  // namespace mn::engine
