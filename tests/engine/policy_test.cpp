#include <algorithm>

#include "base/test.hpp"
#include "engine/policy.hpp"
#include "engine/safety.hpp"
#include "engine/settings.hpp"

using namespace mn;
using namespace mn::engine;
using namespace mn::engine::policy;

TEST(queue_limits_and_stalled) {
    std::vector<QueueEntry> e(6);
    for (int i = 0; i < 6; ++i) {
        e[i].key = i;
        e[i].position = i;
    }
    e[1].stalled = true;
    e[4].wants_download = false;  // seed
    e[5].user_paused = true;
    QueueLimits lim;
    lim.max_downloads = 2;
    lim.max_seeds = 1;
    lim.max_total = 10;
    auto a = decide_queue(e, lim);
    CHECK(a[0]);
    CHECK(a[1]);   // stalled: active but no slot
    CHECK(a[2]);
    CHECK(!a[3]);  // third real download: queued
    CHECK(a[4]);   // seed slot
    CHECK(!a[5]);  // paused
    lim.skip_stalled = false;
    a = decide_queue(e, lim);
    CHECK(a[1]);
    CHECK(!a[2]);
    e[3].force_started = true;
    a = decide_queue(e, lim);
    CHECK(a[3]);
}

TEST(choker_tit_for_tat_and_optimistic) {
    std::vector<ChokeCandidate> p;
    for (u32 i = 1; i <= 10; ++i) {
        ChokeCandidate c;
        c.key = i;
        c.interested = true;
        c.rate_from_them = i * 1000.0;
        c.seconds_connected = 600;
        p.push_back(c);
    }
    p[0].interested = false;
    ChokeOptions o;
    o.slots = 3;
    o.rotate_optimistic = true;
    o.random_seed = 7;
    auto r = decide_unchokes(p, o);
    CHECK_EQ(r.unchoke.size(), size_t(4));
    CHECK(std::find(r.unchoke.begin(), r.unchoke.end(), 10u) != r.unchoke.end());
    CHECK(std::find(r.unchoke.begin(), r.unchoke.end(), 9u) != r.unchoke.end());
    CHECK(std::find(r.unchoke.begin(), r.unchoke.end(), 8u) != r.unchoke.end());
    CHECK(r.optimistic != 0 && r.optimistic != 1);
    // Keeps the optimistic peer between rotations.
    o.rotate_optimistic = false;
    o.current_optimistic = r.optimistic;
    auto r2 = decide_unchokes(p, o);
    CHECK_EQ(r2.optimistic, r.optimistic);
}

TEST(boost_policy) {
    BoostFacts f;
    f.downloading = true;
    f.seconds_active = 200;
    f.peers_known = 3;
    f.peers_connected = 1;
    f.trackers_total = 2;
    f.trackers_working = 0;
    auto a = decide_boost(f, true);
    CHECK(a.add_trackers);
    CHECK(a.reannounce);
    CHECK(a.dht_lookup);
    f.is_private = true;
    a = decide_boost(f, true);
    CHECK(!a.add_trackers);
    CHECK(!a.dht_lookup);
    f.is_private = false;
    f.boost_rounds = 1;
    f.seconds_since_boost = 100;
    a = decide_boost(f, true);
    CHECK(!a.add_trackers);  // cooling down
}

TEST(safety_scan) {
    auto notes = scan_files("Great.Movie.2024.1080p.WEB-DL.x264",
                            {{"Great/Great.Movie.mp4.exe", 2000000}, {"Great/readme.txt", 100}});
    REQUIRE(!notes.empty());
    CHECK(notes[0].severity == Severity::problem);
    notes = scan_files("Show S01", {{"Show/e1.mkv", 900000000}, {"Show/codec.exe", 3000000}});
    REQUIRE(notes.size() == 1);
    CHECK(notes[0].severity == Severity::warning);
    CHECK(scan_files("Linux ISO", {{"distro.iso", 4000000000ull}}).empty());
    CHECK(is_video_path("a/b/C.MKV"));
}

TEST(settings_roundtrip) {
    Settings s;
    s.down_limit = 123456;
    s.encryption = EncryptionPolicy::require;
    s.proxy.type = ProxyType::socks5;
    s.proxy.host = "127.0.0.1";
    s.bind_interface = "wg0";
    auto j = settings_to_json(s);
    auto parsed = Json::parse(j.dump());
    REQUIRE(parsed);
    Settings t = settings_from_json(*parsed);
    CHECK_EQ(t.down_limit, i64(123456));
    CHECK(t.encryption == EncryptionPolicy::require);
    CHECK(t.proxy.type == ProxyType::socks5);
    CHECK_EQ(t.bind_interface, std::string("wg0"));
    Settings bad;
    bad.max_connections = 0;
    bad.enable_tcp = bad.enable_utp = false;
    sanitize(bad);
    CHECK(bad.max_connections >= 10);
    CHECK(bad.enable_tcp);
}
