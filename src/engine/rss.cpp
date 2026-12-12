#include "engine/rss.hpp"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <ctime>
#include <format>

#include "base/strings.hpp"
#include "base/xml.hpp"
#include "engine/magnet.hpp"

namespace mn::engine {

namespace {

i64 days_from_civil(i64 y, unsigned m, unsigned d) {
    y -= m <= 2;
    const i64 era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = static_cast<unsigned>(y - era * 400);
    const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + static_cast<i64>(doe) - 719468;
}

// RFC 822 ("Tue, 10 Jun 2003 04:00:00 GMT") and RFC 3339 ("2003-06-10T04:00:00Z").
i64 parse_date(std::string_view s) {
    s = trim(s);
    if (s.empty()) return 0;
    static const char* months[] = {"jan", "feb", "mar", "apr", "may", "jun", "jul", "aug", "sep", "oct", "nov", "dec"};
    int y = 0, mo = 0, d = 0, h = 0, mi = 0, se = 0;
    i64 tz = 0;
    if (s.size() >= 10 && std::isdigit(static_cast<unsigned char>(s[0])) && s[4] == '-') {
        y = std::atoi(std::string(s.substr(0, 4)).c_str());
        mo = std::atoi(std::string(s.substr(5, 2)).c_str());
        d = std::atoi(std::string(s.substr(8, 2)).c_str());
        if (s.size() >= 19) {
            h = std::atoi(std::string(s.substr(11, 2)).c_str());
            mi = std::atoi(std::string(s.substr(14, 2)).c_str());
            se = std::atoi(std::string(s.substr(17, 2)).c_str());
            auto tzpos = s.find_first_of("+-Z", 19);
            if (tzpos != std::string_view::npos && s[tzpos] != 'Z' && tzpos + 5 < s.size() + 1) {
                int th = std::atoi(std::string(s.substr(tzpos + 1, 2)).c_str());
                int tm = std::atoi(std::string(s.substr(tzpos + 4, 2)).c_str());
                tz = (th * 3600 + tm * 60) * (s[tzpos] == '-' ? -1 : 1);
            }
        }
    } else {
        auto parts = split(s, ' ');
        size_t k = 0;
        if (!parts.empty() && parts[0].find(',') != std::string_view::npos) k = 1;
        if (parts.size() < k + 3) return 0;
        d = std::atoi(std::string(parts[k]).c_str());
        std::string mon = to_lower(parts[k + 1].substr(0, 3));
        for (int m = 0; m < 12; ++m)
            if (mon == months[m]) mo = m + 1;
        y = std::atoi(std::string(parts[k + 2]).c_str());
        if (y < 100) y += 2000;
        if (parts.size() > k + 3) {
            auto t = split(parts[k + 3], ':');
            if (t.size() >= 2) {
                h = std::atoi(std::string(t[0]).c_str());
                mi = std::atoi(std::string(t[1]).c_str());
                if (t.size() > 2) se = std::atoi(std::string(t[2]).c_str());
            }
        }
        if (parts.size() > k + 4) {
            std::string_view z = parts[k + 4];
            if ((z[0] == '+' || z[0] == '-') && z.size() >= 5) {
                int th = std::atoi(std::string(z.substr(1, 2)).c_str());
                int tm = std::atoi(std::string(z.substr(3, 2)).c_str());
                tz = (th * 3600 + tm * 60) * (z[0] == '-' ? -1 : 1);
            }
        }
    }
    if (y < 1970 || mo < 1 || mo > 12 || d < 1 || d > 31) return 0;
    return days_from_civil(y, static_cast<unsigned>(mo), static_cast<unsigned>(d)) * 86400 + h * 3600 + mi * 60 + se - tz;
}

void torznab_attrs(const XmlNode& item, FeedItem& out) {
    for (const auto& c : item.children) {
        if (c->local_name() != "attr") continue;
        const std::string* n = c->attr("name");
        const std::string* v = c->attr("value");
        if (!n || !v) continue;
        if (*n == "size") out.size = parse_uint(*v).value_or(out.size);
        else if (*n == "seeders") out.seeders = static_cast<int>(parse_int(*v).value_or(-1));
        else if (*n == "peers") out.peers = static_cast<int>(parse_int(*v).value_or(-1));
        else if (*n == "infohash") out.info_hash = to_lower(*v);
        else if (*n == "magneturl" && out.link.empty()) out.link = *v;
    }
}

}  // namespace

std::optional<Feed> parse_feed(std::string_view xml, std::string* error) {
    auto root = parse_xml(xml, error);
    if (!root) return std::nullopt;
    Feed feed;
    std::string_view rn = root->local_name();
    if (rn == "feed") {  // Atom
        feed.title = root->child_text("title");
        for (const XmlNode* e : root->children_named("entry")) {
            FeedItem it;
            it.title = e->child_text("title");
            it.guid = e->child_text("id");
            it.pub_date = parse_date(e->child_text("updated"));
            if (!it.pub_date) it.pub_date = parse_date(e->child_text("published"));
            it.description = e->child_text("summary");
            for (const XmlNode* l : e->children_named("link")) {
                const std::string* href = l->attr("href");
                const std::string* type = l->attr("type");
                const std::string* rel = l->attr("rel");
                if (!href) continue;
                bool torrentish = (type && *type == "application/x-bittorrent") || (rel && *rel == "enclosure") ||
                                  istarts_with(*href, "magnet:");
                if (torrentish || it.link.empty()) it.link = *href;
                if (const std::string* len = l->attr("length")) it.size = parse_uint(*len).value_or(it.size);
            }
            torznab_attrs(*e, it);
            feed.items.push_back(std::move(it));
        }
        return feed;
    }
    // RSS 2.0 (<rss><channel><item>) or RSS 1.0 (<rdf:RDF><item>)
    const XmlNode* channel = root->child("channel");
    if (channel) feed.title = channel->child_text("title");
    std::vector<const XmlNode*> items = channel ? channel->children_named("item") : std::vector<const XmlNode*>{};
    for (const XmlNode* i : root->children_named("item")) items.push_back(i);
    for (const XmlNode* i : items) {
        FeedItem it;
        it.title = i->child_text("title");
        it.guid = i->child_text("guid");
        it.description = i->child_text("description");
        it.pub_date = parse_date(i->child_text("pubDate"));
        if (!it.pub_date) it.pub_date = parse_date(i->child_text("date"));
        if (const XmlNode* enc = i->child("enclosure")) {
            if (const std::string* url = enc->attr("url")) it.link = *url;
            if (const std::string* len = enc->attr("length")) it.size = parse_uint(*len).value_or(0);
        }
        if (it.link.empty()) it.link = i->child_text("link");
        if (const XmlNode* m = i->child("magnetURI")) it.link = std::string(trim(m->text));  // some trackers
        if (const XmlNode* h = i->child("infoHash")) it.info_hash = to_lower(trim(h->text));
        if (const XmlNode* ln = i->child("contentLength")) it.size = parse_uint(ln->text).value_or(it.size);
        torznab_attrs(*i, it);
        if (it.info_hash.empty() && istarts_with(it.link, "magnet:")) {
            if (auto m = MagnetLink::parse(it.link); m && m->hashes.v1) it.info_hash = m->hashes.v1->hex();
        }
        if (it.guid.empty()) it.guid = it.link.empty() ? it.title : it.link;
        feed.items.push_back(std::move(it));
    }
    if (!channel && items.empty() && rn != "rss" && rn != "RDF") {
        if (error) *error = "not an RSS or Atom feed";
        return std::nullopt;
    }
    return feed;
}

std::optional<Episode> parse_episode(std::string_view title) {
    std::string t = to_lower(title);
    Episode ep;
    ep.proper = t.find("proper") != std::string::npos || t.find("repack") != std::string::npos ||
                t.find(".real.") != std::string::npos;
    auto num = [&](size_t& i) {
        int v = 0, n = 0;
        while (i < t.size() && std::isdigit(static_cast<unsigned char>(t[i])) && n < 4) {
            v = v * 10 + (t[i] - '0');
            ++i;
            ++n;
        }
        return n ? v : -1;
    };
    auto boundary = [&](size_t i) { return i == 0 || !std::isalnum(static_cast<unsigned char>(t[i - 1])); };
    for (size_t i = 0; i < t.size(); ++i) {
        // S01E02 / S01 (season pack)
        if (t[i] == 's' && boundary(i) && i + 1 < t.size() && std::isdigit(static_cast<unsigned char>(t[i + 1]))) {
            size_t j = i + 1;
            int s = num(j);
            if (j < t.size() && t[j] == 'e' && j + 1 < t.size() && std::isdigit(static_cast<unsigned char>(t[j + 1]))) {
                ++j;
                int e = num(j);
                ep.season = s;
                ep.episode = e;
                return ep;
            }
            if (j >= t.size() || !std::isalnum(static_cast<unsigned char>(t[j]))) {
                ep.season = s;
                ep.episode = -1;
                return ep;
            }
        }
        // 1x02
        if (std::isdigit(static_cast<unsigned char>(t[i])) && boundary(i)) {
            size_t j = i;
            int s = num(j);
            if (j + 1 < t.size() && t[j] == 'x' && std::isdigit(static_cast<unsigned char>(t[j + 1])) && s < 100) {
                ++j;
                int e = num(j);
                ep.season = s;
                ep.episode = e;
                return ep;
            }
        }
    }
    // "Season 2"
    if (auto p = t.find("season "); p != std::string::npos) {
        size_t j = p + 7;
        int s = num(j);
        if (s >= 0) {
            ep.season = s;
            return ep;
        }
    }
    return std::nullopt;
}

namespace {

bool contains_word_set(const std::string& title_lower, std::string_view words) {
    for (std::string_view w : split(words, ' ')) {
        if (w.empty()) continue;
        // "a|b" = either
        bool any = false;
        for (std::string_view alt : split(w, '|'))
            if (!alt.empty() && title_lower.find(to_lower(alt)) != std::string::npos) any = true;
        if (!any) return false;
    }
    return true;
}

bool contains_any(const std::string& title_lower, std::string_view words) {
    for (std::string_view w : split(words, ' '))
        if (!w.empty() && title_lower.find(to_lower(w)) != std::string::npos) return true;
    return false;
}

// qBittorrent-style filter: "1x01-;2x;3x05-3x09;4x01-4x" per season.
bool episode_allowed(std::string_view filter, const Episode& ep) {
    for (std::string_view part : split(filter, ';')) {
        part = trim(part);
        if (part.empty()) continue;
        auto x = part.find('x');
        if (x == std::string_view::npos) continue;
        auto season = parse_int(part.substr(0, x));
        if (!season || *season != ep.season) continue;
        std::string_view rest = part.substr(x + 1);
        if (rest.empty()) return true;  // whole season
        auto dash = rest.find('-');
        if (dash == std::string_view::npos) {
            auto e = parse_int(rest);
            if (e && *e == ep.episode) return true;
            continue;
        }
        auto from = parse_int(rest.substr(0, dash));
        std::string_view to_s = rest.substr(dash + 1);
        if (!from) continue;
        if (to_s.empty()) {
            if (ep.episode >= *from) return true;
            continue;
        }
        auto tx = to_s.find('x');
        auto to = parse_int(tx == std::string_view::npos ? to_s : to_s.substr(tx + 1));
        if (to && ep.episode >= *from && ep.episode <= *to) return true;
    }
    return false;
}

std::string episode_key(const Episode& e) {
    return e.episode < 0 ? std::format("S{:02}", e.season) : std::format("S{:02}E{:02}", e.season, e.episode);
}

}  // namespace

bool RssRule::matches(const FeedItem& item, const std::string& feed_url) const {
    if (!enabled) return false;
    if (!feeds.empty() && std::find(feeds.begin(), feeds.end(), feed_url) == feeds.end()) return false;
    std::string t = to_lower(item.title);
    if (!must_contain.empty() && !contains_word_set(t, must_contain)) return false;
    if (!must_not_contain.empty() && contains_any(t, must_not_contain)) return false;
    auto ep = parse_episode(item.title);
    if (!episode_filter.empty()) {
        if (!ep || !episode_allowed(episode_filter, *ep)) return false;
    }
    if (smart_episode && ep && ep->season >= 0) {
        std::string key = episode_key(*ep);
        if (downloaded_episodes.count(key) && !ep->proper) return false;
        if (downloaded_episodes.count(key + "-proper")) return false;
    }
    return true;
}

void RssRule::mark_downloaded(const FeedItem& item) {
    if (auto ep = parse_episode(item.title); ep && ep->season >= 0) {
        std::string key = episode_key(*ep);
        downloaded_episodes.insert(ep->proper ? key + "-proper" : key);
        downloaded_episodes.insert(key);
    }
    last_match = static_cast<i64>(std::time(nullptr));
}

Json RssRule::to_json() const {
    Json j = Json::object();
    j.set("name", name);
    j.set("enabled", enabled);
    Json f = Json::array();
    for (const auto& u : feeds) f.push(u);
    j.set("feeds", std::move(f));
    j.set("must_contain", must_contain);
    j.set("must_not_contain", must_not_contain);
    j.set("episode_filter", episode_filter);
    j.set("smart_episode", smart_episode);
    j.set("save_path", save_path);
    j.set("category", category);
    j.set("add_paused", add_paused);
    j.set("last_match", last_match);
    Json eps = Json::array();
    for (const auto& e : downloaded_episodes) eps.push(e);
    j.set("downloaded_episodes", std::move(eps));
    return j;
}

RssRule RssRule::from_json(const Json& j) {
    RssRule r;
    r.name = j.get_string("name", "");
    r.enabled = j.get_bool("enabled", true);
    if (const Json* f = j.find("feeds"); f && f->is_array())
        for (const auto& u : f->as_array())
            if (u.is_string()) r.feeds.push_back(u.as_string());
    r.must_contain = j.get_string("must_contain", "");
    r.must_not_contain = j.get_string("must_not_contain", "");
    r.episode_filter = j.get_string("episode_filter", "");
    r.smart_episode = j.get_bool("smart_episode", true);
    r.save_path = j.get_string("save_path", "");
    r.category = j.get_string("category", "");
    r.add_paused = j.get_bool("add_paused", false);
    r.last_match = j.get_int("last_match", 0);
    if (const Json* e = j.find("downloaded_episodes"); e && e->is_array())
        for (const auto& s : e->as_array())
            if (s.is_string()) r.downloaded_episodes.insert(s.as_string());
    return r;
}

}  // namespace mn::engine
