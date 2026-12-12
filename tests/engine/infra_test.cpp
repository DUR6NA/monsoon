#include "base/test.hpp"
#include "engine/ip_filter.hpp"
#include "engine/ratelimit.hpp"
#include "engine/resume.hpp"

using namespace mn;
using namespace mn::engine;

TEST(ratelimit_basic_and_fair) {
    RateLimiter rl;
    auto global = rl.create(100'000);
    auto t1 = rl.create(0);
    std::vector<RateLimiter::Id> path{global, t1};
    // Simulate 10 s with two peers greedily taking; total must be ~limit*10.
    u64 got_a = 0, got_b = 0;
    bool wait_a = false, wait_b = false;
    for (int step = 0; step < 100; ++step) {
        rl.tick(std::chrono::milliseconds(100));
        for (int k = 0; k < 4; ++k) {
            if (!wait_a) {
                i64 g = rl.take(path, 16384);
                got_a += static_cast<u64>(g);
                if (g == 0) {
                    wait_a = true;
                    rl.wait(1, path, 16384, [&](i64 n) {
                        got_a += static_cast<u64>(n);
                        wait_a = false;
                    });
                }
            }
            if (!wait_b) {
                i64 g = rl.take(path, 16384);
                got_b += static_cast<u64>(g);
                if (g == 0) {
                    wait_b = true;
                    rl.wait(2, path, 16384, [&](i64 n) {
                        got_b += static_cast<u64>(n);
                        wait_b = false;
                    });
                }
            }
        }
    }
    u64 total = got_a + got_b;
    CHECK(total > 900'000 && total < 1'100'000);
    CHECK(got_a > total / 4 && got_b > total / 4);
    // Unlimited path never blocks.
    auto free_ch = rl.create(0);
    CHECK_EQ(rl.take({free_ch}, 1 << 20), i64(1 << 20));
    // Debt pauses.
    rl.charge(path, 500'000);
    CHECK(!rl.available(path));
}

TEST(resume_roundtrip) {
    ResumeData r;
    r.hashes.v1 = Hash20::from_hex("08ada5a7a6183aae1e09d831df6748d566095a10");
    r.name = "Sintel";
    r.save_path = "C:/Downloads";
    r.have = Bitfield(13);
    r.have.set(0);
    r.have.set(12);
    r.file_priorities = {4, 0, 7};
    r.file_stamps = {{100, 1700000000}, {0, 0}};
    r.trackers = {{"udp://a:1/announce", 0, false, false}, {"udp://b:2/announce", 1, true, false}};
    r.peers = {*Endpoint::parse("1.2.3.4:5"), *Endpoint::parse("[::1]:6")};
    r.user_paused = true;
    r.tags = {"movies", "4k"};
    auto enc = r.encode();
    auto d = ResumeData::decode(as_bytes(enc));
    REQUIRE(d);
    CHECK(d->hashes == r.hashes);
    CHECK(d->have == r.have);
    CHECK_EQ(d->file_priorities, r.file_priorities);
    CHECK_EQ(d->trackers.size(), size_t(2));
    CHECK(d->trackers[1].auto_added);
    CHECK_EQ(d->peers.size(), size_t(2));
    CHECK(d->user_paused);
    CHECK_EQ(d->tags, r.tags);
    CHECK(!ResumeData::decode(as_bytes("d4:name1:xe")));
}

TEST(ip_filter_formats) {
    IpFilter f;
    size_t n = f.load(
        "# comment\n"
        "001.002.003.000 - 001.002.003.255 , 000 , Bad range\n"
        "010.000.000.000 - 010.255.255.255 , 200 , Allowed\n"
        "Some: Org:5.6.7.0-5.6.7.10\n"
        "192.168.0.0/16\n"
        "2001:db8::/32\n"
        "8.8.8.8\n");
    CHECK_EQ(n, size_t(5));
    CHECK(f.blocked(*IpAddress::parse("1.2.3.4")));
    CHECK(!f.blocked(*IpAddress::parse("1.2.4.4")));
    CHECK(!f.blocked(*IpAddress::parse("10.1.1.1")));
    CHECK(f.blocked(*IpAddress::parse("5.6.7.10")));
    CHECK(!f.blocked(*IpAddress::parse("5.6.7.11")));
    CHECK(f.blocked(*IpAddress::parse("192.168.44.1")));
    CHECK(f.blocked(*IpAddress::parse("2001:db8:1::5")));
    CHECK(!f.blocked(*IpAddress::parse("2001:db9::1")));
    CHECK(f.blocked(*IpAddress::parse("::ffff:8.8.8.8")));
}
