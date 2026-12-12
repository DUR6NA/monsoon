#include "base/test.hpp"
#include "engine/health.hpp"

using namespace mn;
using namespace mn::engine;

namespace {
SwarmFacts healthy() {
    SwarmFacts f;
    f.activity = Activity::downloading;
    f.seconds_active = 600;
    f.session_uptime = 600;
    f.down_rate = 4.0 * 1024 * 1024;
    f.down_rate_peak_recent = 4.5 * 1024 * 1024;
    f.trackers_total = 3;
    f.trackers_working = 3;
    f.dht_nodes = 300;
    f.peers_known = 180;
    f.connect_candidates = 40;
    f.peers_connected = 50;
    f.seeds_connected = 12;
    f.connection_limit = 100;
    f.peers_with_needed = 40;
    f.peers_unchoking_us = 25;
    f.peers_sending = 22;
    f.swarm_seeds = 120;
    f.swarm_leechers = 300;
    f.bytes_remaining = 2ull << 30;
    f.reachability = Reachability::open;
    f.listen_port = 51413;
    return f;
}
bool has(const Health& h, const char* id) {
    for (auto& f : h.findings)
        if (f.id == id) return true;
    return false;
}
}  // namespace

TEST(health_good) {
    auto h = diagnose(healthy());
    CHECK(h.level == Severity::good);
    CHECK(h.bottleneck == Stage::none);
    CHECK_EQ(h.funnel.connected, 50);
}

TEST(health_no_seeds_stall) {
    auto f = healthy();
    f.down_rate = 0;
    f.seeds_connected = 0;
    f.swarm_seeds = 0;
    f.peers_sending = 0;
    f.bytes_unavailable = 300ull << 20;
    auto h = diagnose(f);
    CHECK(h.level == Severity::problem);
    CHECK(has(h, "no-seeds"));
    CHECK(h.bottleneck == Stage::exchange);
    CHECK(h.findings.front().fix == FixKind::add_trackers);
}

TEST(health_download_cap) {
    auto f = healthy();
    f.down_limit = 1024 * 1024;
    f.down_rate = 1000 * 1024;
    auto h = diagnose(f);
    CHECK(has(h, "download-cap"));
    CHECK(h.bottleneck == Stage::transfer);
}

TEST(health_trackers_down_private) {
    auto f = healthy();
    f.is_private = true;
    f.dht_enabled = false;
    f.trackers_total = 1;
    f.trackers_working = 0;
    f.trackers_failing = 1;
    f.tracker_error_sample = "unregistered torrent";
    f.peers_known = 0;
    f.peers_connected = 0;
    f.peers_with_needed = f.peers_unchoking_us = f.peers_sending = 0;
    f.down_rate = 0;
    auto h = diagnose(f);
    CHECK(h.level == Severity::problem);
    CHECK(has(h, "trackers-down"));
    CHECK(h.bottleneck == Stage::discovery);
}

TEST(health_firewalled_and_choked) {
    auto f = healthy();
    f.reachability = Reachability::firewalled;
    f.port_mapping_enabled = false;
    f.down_rate = 50 * 1024;
    f.peers_unchoking_us = 2;
    f.peers_sending = 2;
    f.up_limit = 5 * 1024;
    auto h = diagnose(f);
    CHECK(has(h, "firewalled"));
    CHECK(has(h, "choked"));
    CHECK(has(h, "upload-cap-low"));
}

TEST(health_disk) {
    auto f = healthy();
    f.disk_bound = true;
    f.disk_write_ms_p95 = 1200;
    f.free_space = 1ull << 30;
    auto h = diagnose(f);
    CHECK(has(h, "disk-slow"));
    CHECK(has(h, "disk-space"));
    CHECK(h.level == Severity::problem);
}

TEST(health_states) {
    auto f = healthy();
    f.activity = Activity::queued;
    f.queue_position = 2;
    auto h = diagnose(f);
    CHECK(h.level == Severity::info);
    CHECK(h.findings.front().fix == FixKind::force_start);
    f.activity = Activity::seeding;
    f.peers_interested_in_us = 3;
    h = diagnose(f);
    CHECK(h.level == Severity::good);
}
