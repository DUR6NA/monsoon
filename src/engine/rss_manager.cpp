#include "engine/rss_manager.hpp"

#include <algorithm>
#include <ctime>
#include <format>

#include "base/fs.hpp"
#include "base/json.hpp"
#include "base/log.hpp"
#include "base/strings.hpp"
#include "base/url.hpp"

namespace mn::engine {

namespace {
constexpr size_t kMaxItemsPerFeed = 200;
constexpr size_t kMaxDownloadedKeys = 20000;
constexpr size_t kMaxFeeds = 200;
constexpr size_t kMaxRules = 500;

Json item_to_json(const FeedItem& it) {
    Json j = Json::object();
    j.set("title", it.title);
    j.set("link", it.link);
    if (!it.guid.empty()) j.set("guid", it.guid);
    if (it.pub_date) j.set("pub_date", it.pub_date);
    if (it.size) j.set("size", it.size);
    if (!it.info_hash.empty()) j.set("info_hash", it.info_hash);
    if (it.seeders >= 0) j.set("seeders", it.seeders);
    if (it.peers >= 0) j.set("peers", it.peers);
    return j;
}

FeedItem item_from_json(const Json& j) {
    FeedItem it;
    it.title = j.get_string("title", "");
    it.link = j.get_string("link", "");
    it.guid = j.get_string("guid", "");
    it.pub_date = j.get_int("pub_date", 0);
    it.size = static_cast<u64>(std::max<i64>(0, j.get_int("size", 0)));
    it.info_hash = j.get_string("info_hash", "");
    it.seeders = static_cast<int>(j.get_int("seeders", -1));
    it.peers = static_cast<int>(j.get_int("peers", -1));
    return it;
}

std::string host_of(const std::string& url) {
    if (auto u = Url::parse(url)) return u->host;
    return url;
}
}  // namespace

std::string rss_item_key(const FeedItem& item) {
    if (!item.guid.empty()) return item.guid;
    if (!item.link.empty()) return item.link;
    return item.title;
}

RssManager::RssManager(std::string state_file, Hooks hooks) : path_(std::move(state_file)), hooks_(std::move(hooks)) {}

RssManager::~RssManager() { *alive_ = false; }

void RssManager::load() {
    auto data = fs::read_file(path_);
    if (!data) return;
    auto j = Json::parse(as_string_view(*data));
    if (!j || !j->is_object()) {
        MN_WARN("rss", "rss.json is unreadable; starting with no feeds");
        return;
    }
    if (const Json* fl = j->find("feeds"); fl && fl->is_array())
        for (const auto& fj : fl->as_array()) {
            FeedState f;
            f.url = fj.get_string("url", "");
            if (f.url.empty() || feeds_.size() >= kMaxFeeds) continue;
            f.title = fj.get_string("title", host_of(f.url));
            f.enabled = fj.get_bool("enabled", true);
            f.refresh_minutes = static_cast<int>(std::clamp<i64>(fj.get_int("refresh_minutes", 30), 5, 24 * 60));
            f.last_refresh = fj.get_int("last_refresh", 0);
            f.error = fj.get_string("error", "");
            if (const Json* items = fj.find("items"); items && items->is_array())
                for (const auto& ij : items->as_array())
                    if (f.items.size() < kMaxItemsPerFeed) f.items.push_back(item_from_json(ij));
            feeds_.push_back(std::move(f));
        }
    if (const Json* rl = j->find("rules"); rl && rl->is_array())
        for (const auto& rj : rl->as_array())
            if (rules_.size() < kMaxRules) rules_.push_back(RssRule::from_json(rj));
    if (const Json* dl = j->find("downloaded"); dl && dl->is_array())
        for (const auto& k : dl->as_array())
            if (k.is_string() && downloaded_.insert(k.as_string()).second) downloaded_order_.push_back(k.as_string());
    changed();
}

void RssManager::save() {
    Json j = Json::object();
    Json fl = Json::array();
    for (const auto& f : feeds_) {
        Json fj = Json::object();
        fj.set("url", f.url);
        fj.set("title", f.title);
        fj.set("enabled", f.enabled);
        fj.set("refresh_minutes", f.refresh_minutes);
        fj.set("last_refresh", f.last_refresh);
        if (!f.error.empty()) fj.set("error", f.error);
        Json items = Json::array();
        for (const auto& it : f.items) items.push(item_to_json(it));
        fj.set("items", std::move(items));
        fl.push(std::move(fj));
    }
    j.set("feeds", std::move(fl));
    Json rl = Json::array();
    for (const auto& r : rules_) rl.push(r.to_json());
    j.set("rules", std::move(rl));
    Json dl = Json::array();
    for (const auto& k : downloaded_order_) dl.push(k);
    j.set("downloaded", std::move(dl));
    if (Error e = fs::write_file_atomic(path_, j.dump())) MN_WARN("rss", "couldn't save rss.json: {}", e.message());
}

void RssManager::changed() {
    view_.reset();
    ++version_;
}

RssManager::FeedState* RssManager::find_feed(const std::string& url) {
    for (auto& f : feeds_)
        if (f.url == url) return &f;
    return nullptr;
}

void RssManager::tick(i64 now) {
    for (auto& f : feeds_)
        if (f.enabled && !f.refreshing && now >= f.next_refresh) fetch(f, now);
}

Error RssManager::add_feed(const std::string& raw, i64 now) {
    std::string url(trim(raw));
    auto u = Url::parse(url);
    if (!u || (u->scheme != "http" && u->scheme != "https")) return Error(Errc::invalid_argument, "Feed addresses start with http:// or https://");
    if (find_feed(url)) return Error(Errc::invalid_argument, "That feed is already in your list");
    if (feeds_.size() >= kMaxFeeds) return Error(Errc::too_large, "Too many feeds");
    FeedState f;
    f.url = url;
    f.title = u->host;
    feeds_.push_back(std::move(f));
    fetch(feeds_.back(), now);
    changed();
    save();
    return {};
}

void RssManager::remove_feed(const std::string& url) {
    std::erase_if(feeds_, [&](const FeedState& f) { return f.url == url; });
    for (auto& r : rules_) std::erase(r.feeds, url);
    changed();
    save();
}

void RssManager::refresh(const std::string& url, i64 now) {
    for (auto& f : feeds_)
        if ((url.empty() || f.url == url) && !f.refreshing) fetch(f, now);
}

void RssManager::set_feed_enabled(const std::string& url, bool on) {
    if (FeedState* f = find_feed(url)) {
        f->enabled = on;
        f->next_refresh = 0;
        changed();
        save();
    }
}

void RssManager::fetch(FeedState& f, i64 now) {
    f.refreshing = true;
    f.last_attempt = now;
    changed();
    std::string url = f.url;
    hooks_.fetch(url, [this, url, alive = alive_](Error e, std::string body) {
        if (!*alive) return;
        on_fetched(url, std::move(e), body, static_cast<i64>(std::time(nullptr)));
    });
}

void RssManager::on_fetched(const std::string& url, Error e, const std::string& body, i64 now) {
    FeedState* f = find_feed(url);
    if (!f) return;  // removed meanwhile
    f->refreshing = false;
    auto fail = [&](std::string why) {
        f->error = std::move(why);
        ++f->failures;
        // Retry sooner than the normal interval at first, never more often than every 2 minutes.
        i64 backoff = std::min<i64>(i64{f->refresh_minutes} * 60, 120ll << std::min(f->failures - 1, 5));
        f->next_refresh = now + backoff;
        changed();
        save();
    };
    if (e) return fail(e.message());
    std::string perr;
    auto feed = parse_feed(body, &perr);
    if (!feed) return fail("This address doesn't return a feed" + (perr.empty() ? std::string() : " (" + perr + ")"));

    bool first = f->last_refresh == 0 && f->items.empty();
    std::set<std::string> known;
    for (const auto& it : f->items) known.insert(rss_item_key(it));
    std::vector<FeedItem> items = std::move(feed->items);
    std::stable_sort(items.begin(), items.end(), [](const FeedItem& a, const FeedItem& b) { return a.pub_date > b.pub_date; });
    if (items.size() > kMaxItemsPerFeed) items.resize(kMaxItemsPerFeed);
    if (!feed->title.empty()) f->title = std::string(trim(feed->title));
    f->items = std::move(items);
    f->error.clear();
    f->failures = 0;
    f->last_refresh = now;
    f->next_refresh = now + i64{f->refresh_minutes} * 60;

    // Items present the first time a feed is read are its backlog, not news:
    // rules only act on what appears later (or on "download matching now").
    if (!first) {
        std::vector<const FeedItem*> fresh;
        for (const auto& it : f->items)
            if (!known.contains(rss_item_key(it))) fresh.push_back(&it);
        // Oldest first, so a smart episode filter keeps the first release it sees.
        std::reverse(fresh.begin(), fresh.end());
        apply_rules(*f, fresh);
    }
    changed();
    save();
}

void RssManager::apply_rules(const FeedState& f, const std::vector<const FeedItem*>& fresh) {
    for (const FeedItem* it : fresh) {
        if (downloaded_.contains(rss_item_key(*it))) continue;
        for (auto& r : rules_) {
            if (!r.enabled || !r.matches(*it, f.url)) continue;
            take(&r, *it);
            break;
        }
    }
}

bool RssManager::take(RssRule* rule, const FeedItem& item) {
    std::string key = rss_item_key(item);
    auto failed_later = [this, key, alive = alive_](Error) {
        if (!*alive || !downloaded_.erase(key)) return;  // the session already told the user why
        std::erase(downloaded_order_, key);
        changed();
        save();
    };
    if (Error e = hooks_.add(rule, item, failed_later)) {
        hooks_.notice(Severity::problem, std::format("Couldn't add “{}” from a feed: {}", item.title, e.message()));
        return false;
    }
    if (rule) rule->mark_downloaded(item);
    if (downloaded_.insert(key).second) {
        downloaded_order_.push_back(key);
        while (downloaded_order_.size() > kMaxDownloadedKeys) {
            downloaded_.erase(downloaded_order_.front());
            downloaded_order_.pop_front();
        }
    }
    if (rule) hooks_.notice(Severity::info, std::format("{}: added “{}”", rule->name, item.title));
    changed();
    return true;
}

Error RssManager::set_rule(RssRule rule, const std::string& old_name) {
    rule.name = std::string(trim(rule.name));
    if (rule.name.empty()) return Error(Errc::invalid_argument, "Give the rule a name");
    if (trim(rule.must_contain).empty() && trim(rule.episode_filter).empty())
        return Error(Errc::invalid_argument, "Add words to look for, so the rule doesn't take everything");
    for (const auto& r : rules_)
        if (r.name == rule.name && r.name != old_name) return Error(Errc::invalid_argument, "Another rule has that name");
    auto it = std::find_if(rules_.begin(), rules_.end(), [&](const RssRule& r) { return r.name == old_name; });
    if (it != rules_.end()) {
        // Keep its history so the smart episode filter remembers what it took.
        rule.downloaded_episodes.insert(it->downloaded_episodes.begin(), it->downloaded_episodes.end());
        rule.last_match = std::max(rule.last_match, it->last_match);
        *it = std::move(rule);
    } else {
        if (rules_.size() >= kMaxRules) return Error(Errc::too_large, "Too many rules");
        rules_.push_back(std::move(rule));
    }
    changed();
    save();
    return {};
}

void RssManager::remove_rule(const std::string& name) {
    std::erase_if(rules_, [&](const RssRule& r) { return r.name == name; });
    changed();
    save();
}

Error RssManager::download(const std::string& feed_url, const std::string& key) {
    FeedState* f = find_feed(feed_url);
    if (!f) return Error(Errc::not_found, "That feed is gone");
    for (const auto& it : f->items)
        if (rss_item_key(it) == key) {
            FeedItem copy = it;  // take() may save and reshuffle
            if (!take(nullptr, copy)) return Error(Errc::other, "Couldn't add it");
            save();
            return {};
        }
    return Error(Errc::not_found, "That item is no longer in the feed");
}

int RssManager::download_matching(const std::string& name) {
    auto rit = std::find_if(rules_.begin(), rules_.end(), [&](const RssRule& r) { return r.name == name; });
    if (rit == rules_.end()) return 0;
    int added = 0;
    for (const auto& f : feeds_) {
        std::vector<FeedItem> items(f.items.rbegin(), f.items.rend());  // oldest first
        for (const auto& it : items) {
            if (downloaded_.contains(rss_item_key(it)) || !rit->matches(it, f.url)) continue;
            if (take(&*rit, it)) ++added;
        }
    }
    save();
    return added;
}

const RssRule* RssManager::rule_for(const FeedItem& item, const std::string& feed_url) const {
    for (const auto& r : rules_)
        if (r.enabled && r.matches(item, feed_url)) return &r;
    return nullptr;
}

std::shared_ptr<const RssState> RssManager::view() {
    if (view_) return view_;
    auto st = std::make_shared<RssState>();
    st->version = version_;
    st->rules = rules_;
    for (const auto& f : feeds_) {
        RssFeedView fv;
        fv.url = f.url;
        fv.title = f.title;
        fv.enabled = f.enabled;
        fv.refresh_minutes = f.refresh_minutes;
        fv.last_refresh = f.last_refresh;
        fv.last_attempt = f.last_attempt;
        fv.error = f.error;
        fv.refreshing = f.refreshing;
        for (const auto& it : f.items) {
            RssItemView iv;
            iv.key = rss_item_key(it);
            iv.title = it.title;
            iv.link = it.link;
            iv.pub_date = it.pub_date;
            iv.size = it.size;
            iv.seeders = it.seeders;
            iv.downloaded = downloaded_.contains(iv.key);
            if (!iv.downloaded)
                if (const RssRule* r = rule_for(it, f.url)) iv.rule = r->name;
            fv.items.push_back(std::move(iv));
        }
        st->feeds.push_back(std::move(fv));
    }
    view_ = std::move(st);
    return view_;
}

}  // namespace mn::engine
