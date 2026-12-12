// RSS feeds and auto-download rules, run on the network thread.
//
// Feeds are polled on their own interval; new items are checked against the
// rules in order and the first match is added (with that rule's save path,
// category and paused flag). Rules act on items that appear after they exist;
// "download matching now" applies one explicitly to what's already in the
// feeds. Everything persists in rss.json in the state directory.
#pragma once

#include <deque>
#include <functional>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include "base/error.hpp"
#include "engine/health.hpp"
#include "engine/rss.hpp"

namespace mn::engine {

struct RssItemView {
    std::string key;           // guid, or the link when there is none
    std::string title;
    std::string link;          // .torrent URL or magnet
    i64 pub_date = 0;          // unix seconds, 0 if unknown
    u64 size = 0;
    int seeders = -1;
    bool downloaded = false;   // added by a rule or by hand
    std::string rule;          // the rule that would take it (or took it)
};

struct RssFeedView {
    std::string url;
    std::string title;         // from the feed, else the host name
    bool enabled = true;
    int refresh_minutes = 30;
    i64 last_refresh = 0;      // unix seconds of the last successful fetch
    i64 last_attempt = 0;
    std::string error;         // last failure, empty when fine
    bool refreshing = false;
    std::vector<RssItemView> items;  // newest first
};

struct RssState {
    u64 version = 0;
    std::vector<RssFeedView> feeds;
    std::vector<RssRule> rules;
};

class RssManager {
public:
    struct Hooks {
        // Fetch a URL (HTTP GET); calls back on the network thread.
        std::function<void(const std::string& url, std::function<void(Error, std::string body)> done)> fetch;
        // Add a torrent for a feed item (rule may be null for manual downloads).
        // `failed_later` reports a failure that happens after returning (a
        // .torrent link that couldn't be fetched), so the item can be retried.
        std::function<Error(const RssRule* rule, const FeedItem& item, std::function<void(Error)> failed_later)> add;
        std::function<void(Severity, std::string)> notice;
    };

    RssManager(std::string state_file, Hooks hooks);
    ~RssManager();

    void load();
    void tick(i64 unix_now);  // refreshes feeds that are due

    Error add_feed(const std::string& url, i64 unix_now);
    void remove_feed(const std::string& url);
    void refresh(const std::string& url, i64 unix_now);  // empty = all
    void set_feed_enabled(const std::string& url, bool on);
    // Adds a rule, or replaces the one named `old_name`.
    Error set_rule(RssRule rule, const std::string& old_name);
    void remove_rule(const std::string& name);
    // Adds one item by hand.
    Error download(const std::string& feed_url, const std::string& item_key);
    // Applies a rule to everything currently in the feeds; returns how many it added.
    int download_matching(const std::string& rule_name);

    // Immutable view for snapshots; the same pointer until something changes.
    std::shared_ptr<const RssState> view();

private:
    struct FeedState {
        std::string url, title;
        bool enabled = true;
        int refresh_minutes = 30;
        i64 last_refresh = 0, last_attempt = 0, next_refresh = 0;
        int failures = 0;
        std::string error;
        bool refreshing = false;
        std::vector<FeedItem> items;  // newest first, capped
    };

    void fetch(FeedState& f, i64 unix_now);
    void on_fetched(const std::string& url, Error e, const std::string& body, i64 unix_now);
    void apply_rules(const FeedState& f, const std::vector<const FeedItem*>& fresh);
    bool take(RssRule* rule, const FeedItem& item);
    FeedState* find_feed(const std::string& url);
    const RssRule* rule_for(const FeedItem& item, const std::string& feed_url) const;
    void changed();
    void save();

    std::string path_;
    Hooks hooks_;
    std::vector<FeedState> feeds_;
    std::vector<RssRule> rules_;
    std::set<std::string> downloaded_;   // item keys already added (bounded by order_)
    std::deque<std::string> downloaded_order_;
    std::shared_ptr<const RssState> view_;
    u64 version_ = 0;
    std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);
};

// Stable key for a feed item: its guid, else its link, else its title.
std::string rss_item_key(const FeedItem& item);

}  // namespace mn::engine
