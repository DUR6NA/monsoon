// RSS / Atom / Torznab feeds and auto-download rules.
//
// Rules match feed items by keywords (all must appear), exclusions, an
// optional episode filter ("1x01-;2x" style like qBittorrent, or S01E05), and
// a smart episode filter that never downloads the same episode twice (e.g. a
// 720p and a 1080p release of S02E03) unless it's a PROPER/REPACK.
#pragma once

#include <optional>
#include <set>
#include <string>
#include <vector>

#include "base/json.hpp"
#include "base/types.hpp"

namespace mn::engine {

struct FeedItem {
    std::string title;
    std::string link;          // .torrent URL or magnet
    std::string guid;
    std::string description;
    i64 pub_date = 0;          // unix seconds, 0 if unknown
    u64 size = 0;
    std::string info_hash;     // hex, from torznab attrs or magnet
    int seeders = -1, peers = -1;
};

struct Feed {
    std::string title;
    std::vector<FeedItem> items;
};

// Parses RSS 2.0, RSS 1.0/RDF, Atom and Torznab/Newznab extensions.
std::optional<Feed> parse_feed(std::string_view xml, std::string* error = nullptr);

struct Episode {
    int season = -1;
    int episode = -1;          // -1 = season pack
    bool proper = false;       // PROPER / REPACK / REAL
};
// Extracts season/episode from release names: S01E02, 1x02, S01 (pack), "Season 1".
std::optional<Episode> parse_episode(std::string_view title);

struct RssRule {
    std::string name;
    bool enabled = true;
    std::vector<std::string> feeds;           // feed URLs; empty = all
    std::string must_contain;                 // space-separated words, all required; "|" separates alternatives
    std::string must_not_contain;             // any of these words rejects
    std::string episode_filter;               // "1x01-;2x;3x05-3x09" (empty = none)
    bool smart_episode = true;
    std::string save_path;                    // empty = default
    std::string category;
    bool add_paused = false;
    i64 last_match = 0;
    std::set<std::string> downloaded_episodes;  // "S02E03" keys for the smart filter

    bool matches(const FeedItem& item, const std::string& feed_url) const;
    // Records a download so the smart filter skips other releases of it.
    void mark_downloaded(const FeedItem& item);

    Json to_json() const;
    static RssRule from_json(const Json& j);
};

}  // namespace mn::engine
