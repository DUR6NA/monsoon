#include <algorithm>
#include <set>

#include "base/bencode.hpp"
#include "base/test.hpp"
#include "base/url.hpp"
#include "tracker/tracker_pool.hpp"

using namespace mn;
using namespace mn::tracker;

namespace {
constexpr i64 kNow = 1'750'000'000;
bool has(const std::vector<std::string>& v, std::string_view s) { return std::find(v.begin(), v.end(), s) != v.end(); }
}  // namespace

TEST(pool_builtin_list_and_candidates) {
    TrackerPool pool(true, kNow);
    CHECK(pool.size() >= 15);
    for (std::string_view u : TrackerPool::builtin_trackers()) {
        const TrackerReputation* r = pool.find(u);
        REQUIRE(r);
        CHECK(r->origin == PoolOrigin::builtin);
    }
    CHECK(pool.find("UDP://Tracker.OpenTrackr.org:1337/announce/") != nullptr);
    CHECK(pool.find("https://tracker.tamersunion.org/announce") != nullptr);  // default port folded

    std::vector<std::string> exclude{"http://tracker.opentrackr.org:1337/announce"};
    auto c = pool.candidates(100, exclude, kNow);
    CHECK(!c.empty());
    std::set<std::string> hosts;
    for (const auto& u : c) {
        auto parsed = Url::parse(u);
        REQUIRE(parsed);
        CHECK(hosts.insert(parsed->host).second);           // one per host
        CHECK(parsed->host != "tracker.opentrackr.org");    // host of an excluded URL
    }
    CHECK_EQ(pool.candidates(3, {}, kNow).size(), size_t(3));
}

TEST(pool_ranking_learns_from_results) {
    TrackerPool pool(false);
    pool.add("udp://good.example:1337/announce", PoolOrigin::list, kNow);
    pool.add("udp://slow.example:1337/announce", PoolOrigin::list, kNow);
    pool.add("udp://flaky.example:1337/announce", PoolOrigin::list, kNow);
    pool.add("udp://dead.example:1337/announce", PoolOrigin::list, kNow);
    for (int i = 0; i < 10; ++i) {
        pool.record_success("udp://good.example:1337/announce", Millis(80), 150, kNow);
        pool.record_success("udp://slow.example:1337/announce", Millis(4000), 20, kNow);
    }
    for (int i = 0; i < 5; ++i) {
        pool.record_success("udp://flaky.example:1337/announce", Millis(100), 100, kNow - 7200);
        pool.record_failure("udp://flaky.example:1337/announce", kNow - 7200);
    }
    for (int i = 0; i < 12; ++i) pool.record_failure("udp://dead.example:1337/announce", kNow - 4 * 86400);

    const TrackerReputation* g = pool.find("udp://good.example:1337/announce");
    REQUIRE(g);
    CHECK_EQ(g->attempts, u32(10));
    CHECK_EQ(g->successes, u32(10));
    CHECK(g->mean_response_ms > 79.0 && g->mean_response_ms < 81.0);
    CHECK(g->mean_peers > 149.0 && g->mean_peers < 151.0);
    CHECK_EQ(pool.find("udp://dead.example:1337/announce")->consecutive_failures, u32(12));

    auto c = pool.candidates(10, {}, kNow);
    REQUIRE(c.size() == 3);
    CHECK_EQ(c[0], std::string("udp://good.example:1337/announce"));
    CHECK(!has(c, "udp://dead.example:1337/announce"));
    CHECK(pool.score(*g, kNow) > pool.score(*pool.find("udp://slow.example:1337/announce"), kNow));

    // A tracker failing right now is rested.
    for (int i = 0; i < 3; ++i) pool.record_failure("udp://good.example:1337/announce", kNow);
    CHECK(!has(pool.candidates(10, {}, kNow), "udp://good.example:1337/announce"));
    CHECK(has(pool.candidates(10, {}, kNow + 3600), "udp://good.example:1337/announce"));
    pool.record_success("udp://good.example:1337/announce", Millis(80), 150, kNow + 3600);
    CHECK_EQ(pool.find("udp://good.example:1337/announce")->consecutive_failures, u32(0));
}

TEST(pool_learned_urls_need_successes_and_no_secrets) {
    TrackerPool pool(false);
    for (int i = 0; i < 2; ++i) pool.record_success("udp://learned.example:6969/announce", Millis(50), 50, kNow);
    pool.record_success("http://private.example/announce?passkey=abc", Millis(50), 50, kNow);
    for (int i = 0; i < 5; ++i)
        pool.record_success("http://private2.example/0123456789abcdef/announce", Millis(50), 50, kNow);
    CHECK(pool.find("udp://learned.example:6969/announce")->origin == PoolOrigin::learned);
    CHECK(pool.candidates(10, {}, kNow).empty());
    pool.record_success("udp://learned.example:6969/announce", Millis(50), 50, kNow);
    auto c = pool.candidates(10, {}, kNow);
    REQUIRE(c.size() == 1);
    CHECK_EQ(c[0], std::string("udp://learned.example:6969/announce"));
    // Unsupported or invalid URLs are never recorded.
    pool.record_success("wss://tracker.openwebtorrent.com", Millis(1), 1, kNow);
    pool.record_failure("not a url", kNow);
    CHECK_EQ(pool.size(), size_t(3));
}

TEST(pool_merge_plain_text_lists) {
    TrackerPool pool(false);
    std::string text =
        "udp://tracker.opentrackr.org:1337/announce\n"
        "\n"
        "# comment line\n"
        "UDP://Tracker.OpenTrackr.org:1337/announce/\r\n"   // duplicate after normalisation
        "  https://tracker.example.org:443/announce  \n"
        "https://tracker.example.org/announce\n"            // duplicate (default port)
        "http://t2.example/announce, udp://t3.example:80\n"
        "wss://tracker.openwebtorrent.com\n"                // unsupported
        "udp://no-port.example/announce\n"                  // invalid
        "garbage\n";
    auto r = pool.merge_list(text, kNow);
    CHECK_EQ(r.added, size_t(4));
    CHECK_EQ(r.duplicates, size_t(2));
    CHECK_EQ(r.invalid, size_t(3));
    CHECK(pool.find("udp://t3.example:80/announce") != nullptr);
    CHECK(pool.find("udp://t3.example:80/announce")->origin == PoolOrigin::list);

    // Merging again only finds duplicates; a user add upgrades the origin.
    auto again = pool.merge_list(text, kNow);
    CHECK_EQ(again.added, size_t(0));
    CHECK(pool.add("http://t2.example/announce", PoolOrigin::user, kNow));
    CHECK(pool.find("http://t2.example/announce")->origin == PoolOrigin::user);
    CHECK(pool.add("http://t2.example/announce", PoolOrigin::list, kNow));
    CHECK(pool.find("http://t2.example/announce")->origin == PoolOrigin::user);

    // Removal blocks re-adding from lists and learning.
    CHECK(pool.remove("udp://t3.example:80"));
    CHECK(pool.blocked("udp://t3.example:80/announce"));
    pool.merge_list("udp://t3.example:80/announce\n", kNow);
    pool.record_success("udp://t3.example:80/announce", Millis(1), 1, kNow);
    CHECK(pool.find("udp://t3.example:80/announce") == nullptr);
    CHECK(pool.add("udp://t3.example:80/announce", PoolOrigin::user, kNow));
    CHECK(pool.find("udp://t3.example:80/announce") != nullptr);
}

TEST(pool_persistence_round_trip) {
    TrackerPool pool(true, kNow);
    pool.merge_list("udp://extra.example:6969/announce\n", kNow);
    for (int i = 0; i < 4; ++i) pool.record_success("udp://extra.example:6969/announce", Millis(120), 33, kNow);
    pool.record_failure("udp://extra.example:6969/announce", kNow + 10);
    pool.remove("udp://open.stealth.si:80/announce");
    std::string saved = pool.save();

    TrackerPool loaded(true, 0);
    REQUIRE(!loaded.load(as_bytes(saved)));
    const TrackerReputation* r = loaded.find("udp://extra.example:6969/announce");
    REQUIRE(r);
    CHECK(r->origin == PoolOrigin::list);
    CHECK_EQ(r->attempts, u32(5));
    CHECK_EQ(r->successes, u32(4));
    CHECK_EQ(r->consecutive_failures, u32(1));
    CHECK_EQ(static_cast<i64>(r->mean_response_ms), i64(120));
    CHECK(r->mean_peers > 32.9 && r->mean_peers < 33.1);
    CHECK_EQ(r->last_failure, kNow + 10);
    CHECK(loaded.find("udp://open.stealth.si:80/announce") == nullptr);
    CHECK(loaded.blocked("udp://open.stealth.si:80/announce"));
    CHECK(loaded.find("udp://tracker.opentrackr.org:1337/announce") != nullptr);
    CHECK_EQ(loaded.size(), pool.size());
    CHECK_EQ(loaded.save(), saved);

    // Hostile or broken input.
    TrackerPool bad(false);
    CHECK(bad.load(as_bytes(std::string("garbage"))));
    CHECK(bad.load(as_bytes(std::string("d7:versioni1ee"))));
    BValue root = BValue::make_dict();
    BValue list = BValue::make_list();
    BValue e1 = BValue::make_dict();
    e1.set("url", "udp://ok.example:1/announce");
    e1.set("attempts", -5);
    e1.set("successes", 99);
    e1.set("origin", 77);
    list.push(std::move(e1));
    BValue e2 = BValue::make_dict();
    e2.set("url", "javascript:alert(1)");
    list.push(std::move(e2));
    list.push(BValue(3));
    root.set("trackers", std::move(list));
    REQUIRE(!bad.from_bencode(root));
    REQUIRE(bad.size() == 1);
    const TrackerReputation* ok = bad.find("udp://ok.example:1/announce");
    REQUIRE(ok);
    CHECK_EQ(ok->attempts, u32(0));
    CHECK_EQ(ok->successes, u32(0));
    CHECK(ok->origin == PoolOrigin::user);
}

TEST(pool_capacity_evicts_worst_learned) {
    TrackerPool pool(false);
    pool.set_max_entries(16);
    pool.add("udp://keep.example:1/announce", PoolOrigin::user, kNow);
    for (int i = 0; i < 40; ++i) {
        std::string u = "udp://t" + std::to_string(i) + ".example:1/announce";
        if (i % 2)
            pool.record_success(u, Millis(10), 10, kNow);
        else
            pool.record_failure(u, kNow);
    }
    CHECK(pool.size() <= 16);
    CHECK(pool.find("udp://keep.example:1/announce") != nullptr);
    CHECK(pool.find("udp://t39.example:1/announce") != nullptr);
}
