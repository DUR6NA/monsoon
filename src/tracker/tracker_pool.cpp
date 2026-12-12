#include "tracker/tracker_pool.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <unordered_set>

#include "base/strings.hpp"
#include "base/url.hpp"
#include "tracker/tracker_url.hpp"

namespace mn::tracker {

namespace {

constexpr std::array<std::string_view, 19> kBuiltin = {
    "udp://tracker.opentrackr.org:1337/announce",
    "udp://open.stealth.si:80/announce",
    "udp://tracker.torrent.eu.org:451/announce",
    "udp://exodus.desync.com:6969/announce",
    "udp://explodie.org:6969/announce",
    "udp://open.demonii.com:1337/announce",
    "udp://tracker.dler.org:6969/announce",
    "udp://tracker.theoks.net:6969/announce",
    "udp://opentracker.io:6969/announce",
    "udp://tracker-udp.gbitt.info:80/announce",
    "udp://tracker.tiny-vps.com:6969/announce",
    "udp://tracker.moeking.me:6969/announce",
    "udp://p4p.arenabg.com:1337/announce",
    "udp://tracker.openbittorrent.com:6969/announce",
    "udp://retracker01-msk-virt.corbina.net:80/announce",
    "udp://tracker.bittor.pw:1337/announce",
    "https://tracker.tamersunion.org:443/announce",
    "https://tracker.gbitt.info:443/announce",
    "http://tracker.opentrackr.org:1337/announce",
};

int origin_rank(PoolOrigin o) {
    switch (o) {
        case PoolOrigin::learned: return 0;
        case PoolOrigin::builtin: return 1;
        case PoolOrigin::list: return 2;
        case PoolOrigin::user: return 3;
    }
    return 0;
}

double origin_prior(PoolOrigin o) {
    switch (o) {
        case PoolOrigin::user: return 0.85;
        case PoolOrigin::builtin: return 0.7;
        case PoolOrigin::list: return 0.65;
        case PoolOrigin::learned: return 0.5;
    }
    return 0.5;
}

std::optional<std::string> normalise_supported(std::string_view url) {
    if (protocol_of(url) == Protocol::unsupported) return std::nullopt;
    return normalize_tracker_url(url);
}

std::string host_of(std::string_view normalised) {
    auto u = Url::parse(normalised);
    return u ? u->host : std::string(normalised);
}

// Keeps statistics weighted towards recent behaviour and bounded.
void decay(TrackerReputation& r) {
    if (r.attempts > 1000) {
        r.attempts /= 2;
        r.successes /= 2;
    }
}

i64 clamp_i64(const BValue& d, std::string_view key, i64 lo, i64 hi) {
    auto v = d.get_int(key);
    if (!v) return lo;
    return std::clamp(*v, lo, hi);
}

}  // namespace

const char* pool_origin_name(PoolOrigin o) {
    switch (o) {
        case PoolOrigin::builtin: return "built-in";
        case PoolOrigin::list: return "tracker list";
        case PoolOrigin::learned: return "learned";
        case PoolOrigin::user: return "user";
    }
    return "learned";
}

std::span<const std::string_view> TrackerPool::builtin_trackers() { return kBuiltin; }

TrackerPool::TrackerPool(bool with_builtin, i64 now_unix) {
    if (with_builtin)
        for (std::string_view u : kBuiltin) add(u, PoolOrigin::builtin, now_unix);
}

TrackerReputation* TrackerPool::lookup_or_add(std::string_view url, i64 now_unix) {
    auto n = normalise_supported(url);
    if (!n) return nullptr;
    if (auto it = entries_.find(*n); it != entries_.end()) return &it->second;
    if (blocked_.contains(*n)) return nullptr;
    if (entries_.size() >= max_entries_) enforce_cap(now_unix, max_entries_ - 1);
    TrackerReputation r;
    r.url = *n;
    r.origin = PoolOrigin::learned;
    r.added = now_unix;
    return &entries_.emplace(*n, std::move(r)).first->second;
}

void TrackerPool::record_success(std::string_view url, Millis response_time, size_t peers, i64 now_unix) {
    TrackerReputation* r = lookup_or_add(url, now_unix);
    if (!r) return;
    ++r->attempts;
    ++r->successes;
    r->consecutive_failures = 0;
    r->last_success = now_unix;
    double rt = static_cast<double>(std::max<i64>(0, response_time.count()));
    double p = static_cast<double>(peers);
    if (r->successes == 1) {
        r->mean_response_ms = rt;
        r->mean_peers = p;
    } else {
        constexpr double a = 0.2;
        r->mean_response_ms += a * (rt - r->mean_response_ms);
        r->mean_peers += a * (p - r->mean_peers);
    }
    decay(*r);
}

void TrackerPool::record_failure(std::string_view url, i64 now_unix) {
    TrackerReputation* r = lookup_or_add(url, now_unix);
    if (!r) return;
    ++r->attempts;
    if (r->consecutive_failures < 1'000'000) ++r->consecutive_failures;
    r->last_failure = now_unix;
    decay(*r);
}

bool TrackerPool::add(std::string_view url, PoolOrigin origin, i64 now_unix) {
    auto n = normalise_supported(url);
    if (!n) return false;
    if (origin == PoolOrigin::user) {
        blocked_.erase(*n);
    } else if (blocked_.contains(*n)) {
        return true;  // known, deliberately excluded
    }
    if (auto it = entries_.find(*n); it != entries_.end()) {
        if (origin_rank(origin) > origin_rank(it->second.origin)) it->second.origin = origin;
        return true;
    }
    if (entries_.size() >= max_entries_) enforce_cap(now_unix, max_entries_ - 1);
    TrackerReputation r;
    r.url = *n;
    r.origin = origin;
    r.added = now_unix;
    entries_.emplace(*n, std::move(r));
    return true;
}

bool TrackerPool::remove(std::string_view url) {
    auto n = normalize_tracker_url(url);
    if (!n) return false;
    blocked_.insert(*n);
    return entries_.erase(*n) > 0;
}

bool TrackerPool::blocked(std::string_view url) const {
    auto n = normalize_tracker_url(url);
    return n && blocked_.contains(*n);
}

TrackerPool::MergeResult TrackerPool::merge_list(std::string_view text, i64 now_unix, PoolOrigin origin) {
    MergeResult res;
    constexpr size_t kMaxText = 4u << 20;
    constexpr size_t kMaxTokens = 20000;
    if (text.size() > kMaxText) text = text.substr(0, kMaxText);
    size_t tokens = 0;
    for (std::string_view line : split(text, '\n')) {
        line = trim(line);
        if (line.empty() || line[0] == '#') continue;
        size_t i = 0;
        while (i < line.size()) {
            auto is_sep = [](char c) { return c == ' ' || c == '\t' || c == '\r' || c == ',' || c == ';'; };
            while (i < line.size() && is_sep(line[i])) ++i;
            size_t start = i;
            while (i < line.size() && !is_sep(line[i])) ++i;
            if (start == i) break;
            if (++tokens > kMaxTokens) return res;
            std::string_view tok = line.substr(start, i - start);
            auto n = normalise_supported(tok);
            if (!n) {
                ++res.invalid;
                continue;
            }
            if (entries_.contains(*n) || blocked_.contains(*n)) {
                ++res.duplicates;
                if (!blocked_.contains(*n)) add(*n, origin, now_unix);  // may upgrade origin
                continue;
            }
            if (add(*n, origin, now_unix)) ++res.added;
        }
    }
    return res;
}

double TrackerPool::score(const TrackerReputation& r, i64 now_unix) const {
    double prior = origin_prior(r.origin);
    double rate = (static_cast<double>(r.successes) + 2.0 * prior) / (static_cast<double>(r.attempts) + 2.0);
    double fail_penalty = std::pow(0.7, static_cast<double>(std::min<u32>(r.consecutive_failures, 12)));
    double peers = r.successes ? 0.6 + 0.4 * std::min(1.0, std::log1p(r.mean_peers) / std::log1p(100.0)) : 0.8;
    double speed = r.successes ? 0.7 + 0.3 / (1.0 + r.mean_response_ms / 1500.0) : 0.85;
    double recency = 1.0;
    if (r.last_success > 0) {
        i64 age = now_unix - r.last_success;
        if (age < 24 * 3600) recency = 1.1;
        else if (age > 30 * 24 * 3600) recency = 0.85;
    }
    return std::min(1.0, rate * fail_penalty * peers * speed * recency);
}

bool TrackerPool::suggestible(const TrackerReputation& r, i64 now_unix) const {
    if (protocol_of(r.url) == Protocol::unsupported) return false;
    if (r.origin == PoolOrigin::learned && (!looks_public_tracker_url(r.url) || r.successes < 3)) return false;
    // Dead: many failures in a row and nothing recent.
    if (r.consecutive_failures >= 10 && (r.last_success == 0 || now_unix - r.last_success > 3 * 24 * 3600))
        return false;
    // Failing right now: give it a rest.
    if (r.consecutive_failures >= 3 && now_unix - r.last_failure < 30 * 60) return false;
    return true;
}

std::vector<std::string> TrackerPool::candidates(size_t max, std::span<const std::string> exclude,
                                                 i64 now_unix) const {
    std::unordered_set<std::string> excluded_hosts;
    for (const auto& e : exclude) {
        if (auto n = normalize_tracker_url(e)) excluded_hosts.insert(host_of(*n));
    }
    std::vector<std::pair<double, const TrackerReputation*>> ranked;
    for (const auto& [url, r] : entries_) {
        if (!suggestible(r, now_unix)) continue;
        ranked.emplace_back(score(r, now_unix), &r);
    }
    std::sort(ranked.begin(), ranked.end(), [](const auto& a, const auto& b) {
        if (a.first != b.first) return a.first > b.first;
        return a.second->url < b.second->url;
    });
    std::vector<std::string> out;
    std::unordered_set<std::string> used_hosts = excluded_hosts;
    for (const auto& [s, r] : ranked) {
        if (out.size() >= max) break;
        std::string host = host_of(r->url);
        if (!used_hosts.insert(host).second) continue;
        out.push_back(r->url);
    }
    return out;
}

const TrackerReputation* TrackerPool::find(std::string_view url) const {
    auto n = normalize_tracker_url(url);
    if (!n) return nullptr;
    auto it = entries_.find(*n);
    return it == entries_.end() ? nullptr : &it->second;
}

std::vector<TrackerReputation> TrackerPool::entries() const {
    std::vector<TrackerReputation> out;
    out.reserve(entries_.size());
    for (const auto& [url, r] : entries_) out.push_back(r);
    std::sort(out.begin(), out.end(), [](const auto& a, const auto& b) { return a.url < b.url; });
    return out;
}

void TrackerPool::set_max_entries(size_t n) {
    max_entries_ = std::max<size_t>(n, 16);
    enforce_cap(0, max_entries_);
}

void TrackerPool::enforce_cap(i64 now_unix, size_t limit) {
    while (entries_.size() > limit) {
        // Evict the worst learned entry, then the worst list entry. Built-in
        // and user entries are never evicted.
        const TrackerReputation* worst = nullptr;
        double worst_score = 0;
        for (PoolOrigin o : {PoolOrigin::learned, PoolOrigin::list}) {
            for (const auto& [url, r] : entries_) {
                if (r.origin != o) continue;
                double s = score(r, now_unix);
                if (!worst || s < worst_score) {
                    worst = &r;
                    worst_score = s;
                }
            }
            if (worst) break;
        }
        if (!worst) return;
        entries_.erase(worst->url);
    }
}

BValue TrackerPool::to_bencode() const {
    BValue root = BValue::make_dict();
    root.set("version", 1);
    BValue list = BValue::make_list();
    for (const auto& r : entries()) {
        BValue d = BValue::make_dict();
        d.set("url", r.url);
        d.set("origin", static_cast<int>(r.origin));
        d.set("attempts", r.attempts);
        d.set("successes", r.successes);
        d.set("consecutive_failures", r.consecutive_failures);
        d.set("response_ms", static_cast<i64>(std::llround(r.mean_response_ms)));
        d.set("peers_x100", static_cast<i64>(std::llround(r.mean_peers * 100.0)));
        d.set("last_success", r.last_success);
        d.set("last_failure", r.last_failure);
        d.set("added", r.added);
        list.push(std::move(d));
    }
    root.set("trackers", std::move(list));
    std::vector<std::string> blocked(blocked_.begin(), blocked_.end());
    std::sort(blocked.begin(), blocked.end());
    BValue bl = BValue::make_list();
    for (auto& b : blocked) bl.push(b);
    root.set("blocked", std::move(bl));
    return root;
}

Error TrackerPool::from_bencode(const BValue& v) {
    if (!v.is_dict()) return Error(Errc::protocol_error, "tracker pool: not a dictionary");
    const BValue::List* list = v.get_list("trackers");
    if (!list) return Error(Errc::protocol_error, "tracker pool: missing tracker list");

    std::unordered_set<std::string> blocked;
    if (const BValue::List* bl = v.get_list("blocked")) {
        for (const auto& b : *bl) {
            if (!b.is_string()) continue;
            if (auto n = normalize_tracker_url(b.as_string())) blocked.insert(*n);
            if (blocked.size() >= max_entries_) break;
        }
    }

    std::unordered_map<std::string, TrackerReputation> loaded;
    for (const auto& item : *list) {
        if (loaded.size() >= max_entries_) break;
        if (!item.is_dict()) continue;
        const std::string* url = item.get_string("url");
        if (!url) continue;
        auto n = normalise_supported(*url);
        if (!n || blocked.contains(*n)) continue;
        TrackerReputation r;
        r.url = *n;
        i64 o = clamp_i64(item, "origin", 0, 3);
        r.origin = static_cast<PoolOrigin>(o);
        constexpr i64 kMaxCount = 1'000'000'000;
        r.attempts = static_cast<u32>(clamp_i64(item, "attempts", 0, kMaxCount));
        r.successes = static_cast<u32>(clamp_i64(item, "successes", 0, r.attempts));
        r.consecutive_failures =
            static_cast<u32>(clamp_i64(item, "consecutive_failures", 0, r.attempts - r.successes));
        r.mean_response_ms = static_cast<double>(clamp_i64(item, "response_ms", 0, 600'000));
        r.mean_peers = static_cast<double>(clamp_i64(item, "peers_x100", 0, 100'000'000)) / 100.0;
        constexpr i64 kMaxTime = i64(1) << 40;
        r.last_success = clamp_i64(item, "last_success", 0, kMaxTime);
        r.last_failure = clamp_i64(item, "last_failure", 0, kMaxTime);
        r.added = clamp_i64(item, "added", 0, kMaxTime);
        loaded[r.url] = std::move(r);
    }
    // Built-in entries that are not in the file (new in this version) stay.
    for (auto& [url, r] : entries_) {
        if (r.origin == PoolOrigin::builtin && !loaded.contains(url) && !blocked.contains(url))
            loaded.emplace(url, r);
    }
    // Entries saved as built-in that we no longer ship are downgraded to list.
    for (auto& [url, r] : loaded) {
        if (r.origin != PoolOrigin::builtin) continue;
        bool shipped = false;
        for (std::string_view b : kBuiltin)
            if (auto nb = normalize_tracker_url(b); nb && *nb == url) shipped = true;
        if (!shipped) r.origin = PoolOrigin::list;
    }
    entries_ = std::move(loaded);
    blocked_ = std::move(blocked);
    return {};
}

Error TrackerPool::load(ByteSpan data) {
    BValue v;
    std::string err;
    BDecodeOptions o;
    o.max_depth = 8;
    o.max_items = 400'000;
    if (!bdecode(data, v, &err, nullptr, o)) return Error(Errc::protocol_error, "tracker pool: " + err);
    return from_bencode(v);
}

}  // namespace mn::tracker
