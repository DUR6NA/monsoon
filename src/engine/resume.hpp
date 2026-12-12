// Fast-resume data: everything needed to restart a torrent without
// re-checking its files. Stored next to the .torrent as "<id>.resume"
// (bencoded) and written atomically.
#pragma once

#include <optional>
#include <string>
#include <vector>

#include "base/bitfield.hpp"
#include "base/endpoint.hpp"
#include "base/error.hpp"
#include "base/hash.hpp"

namespace mn::engine {

struct ResumeTracker {
    std::string url;
    int tier = 0;
    bool auto_added = false;
    bool user_added = false;
};

struct ResumeData {
    InfoHashes hashes;
    std::string name;
    std::string save_path;
    std::string magnet_name;               // dn from the magnet while metadata is missing
    i64 added_time = 0;
    i64 completed_time = 0;
    i64 active_seconds = 0;
    i64 seeding_seconds = 0;
    u64 uploaded = 0;
    u64 downloaded = 0;
    Bitfield have;                         // verified pieces
    std::vector<u8> file_priorities;
    std::vector<std::pair<int, std::string>> renamed_files;
    // File sizes and mtimes at save time; when they still match on startup the
    // have-bitfield is trusted, otherwise the torrent is rechecked.
    std::vector<std::pair<u64, i64>> file_stamps;
    std::vector<ResumeTracker> trackers;
    std::vector<std::string> web_seeds;
    std::vector<Endpoint> peers;           // recently good peers
    bool user_paused = false;
    bool force_started = false;
    bool sequential = false;
    int queue_position = 0;
    i64 down_limit = 0;
    i64 up_limit = 0;
    int max_connections = 0;
    std::string category;
    std::vector<std::string> tags;
    int boost_rounds = 0;
    bool seed_goal_reached = false;

    std::string encode() const;
    static std::optional<ResumeData> decode(ByteSpan data, Error* err = nullptr);
};

}  // namespace mn::engine
