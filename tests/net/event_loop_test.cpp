#include <atomic>
#include <thread>

#include "base/random.hpp"
#include "net_test_util.hpp"

using namespace mn;
using namespace mn::net;
using namespace mn::net::testutil;

TEST(loop_timers_fire_in_deadline_order) {
    EventLoop loop;
    std::vector<int> order;
    loop.add_timer(30ms, [&] { order.push_back(30); });
    loop.add_timer(10ms, [&] { order.push_back(10); });
    loop.add_timer(20ms, [&] { order.push_back(20); });
    loop.add_timer(0ms, [&] { order.push_back(0); });
    u64 cancelled = loop.add_timer(15ms, [&] { order.push_back(15); });
    loop.cancel_timer(cancelled);
    loop.cancel_timer(cancelled);  // idempotent
    loop.cancel_timer(987654);     // unknown id: no-op
    REQUIRE(run_until(loop, [&] { return order.size() == 4; }, 2s));
    CHECK_EQ(order, (std::vector<int>{0, 10, 20, 30}));
    loop.run_for(30ms);
    CHECK_EQ(order.size(), size_t(4));
    CHECK_EQ(loop.stats().timers_active, u64(0));
}

TEST(loop_timer_never_fires_early) {
    EventLoop loop;
    auto t0 = Clock::now();
    TimePoint fired{};
    loop.add_timer(25ms, [&] { fired = Clock::now(); });
    REQUIRE(run_until(loop, [&] { return fired != TimePoint{}; }, 2s));
    CHECK(fired - t0 >= 25ms);
}

TEST(loop_many_timers) {
    EventLoop loop;
    constexpr int kN = 5000;
    std::vector<std::pair<TimePoint, int>> fired;
    std::vector<TimePoint> deadline(kN);
    std::vector<u64> ids;
    int expected = 0;
    for (int i = 0; i < kN; ++i) {
        auto d = std::chrono::milliseconds(random_range(0, 150));
        deadline[static_cast<size_t>(i)] = Clock::now() + d;
        ids.push_back(loop.add_timer(d, [&, i] { fired.emplace_back(Clock::now(), i); }));
    }
    // Cancel every third timer.
    std::vector<bool> cancelled(kN, false);
    for (int i = 0; i < kN; i += 3) {
        loop.cancel_timer(ids[static_cast<size_t>(i)]);
        cancelled[static_cast<size_t>(i)] = true;
    }
    for (int i = 0; i < kN; ++i) expected += cancelled[static_cast<size_t>(i)] ? 0 : 1;
    REQUIRE(run_until(loop, [&] { return static_cast<int>(fired.size()) == expected; }, 5s));
    loop.run_for(20ms);
    CHECK_EQ(static_cast<int>(fired.size()), expected);
    bool ordered = true, early = false, wrong = false;
    for (size_t k = 0; k < fired.size(); ++k) {
        int i = fired[k].second;
        if (cancelled[static_cast<size_t>(i)]) wrong = true;
        if (fired[k].first < deadline[static_cast<size_t>(i)]) early = true;
        if (k > 0 && deadline[static_cast<size_t>(fired[k - 1].second)] > deadline[static_cast<size_t>(i)] + 2ms) ordered = false;
    }
    CHECK(!wrong);
    CHECK(!early);
    CHECK(ordered);
}

TEST(loop_post_from_other_threads_is_fifo_per_thread) {
    EventLoop loop;
    constexpr int kThreads = 4, kPer = 2000;
    std::vector<std::vector<int>> seen(kThreads);
    std::atomic<int> total{0};
    std::vector<std::thread> ts;
    for (int t = 0; t < kThreads; ++t) {
        ts.emplace_back([&, t] {
            for (int i = 0; i < kPer; ++i)
                loop.post([&, t, i] {
                    CHECK(loop.in_loop_thread());
                    seen[static_cast<size_t>(t)].push_back(i);
                    total.fetch_add(1);
                });
        });
    }
    std::thread runner([&] { loop.run(); });
    for (auto& t : ts) t.join();
    auto end = Clock::now() + 5s;
    while (total.load() < kThreads * kPer && Clock::now() < end) std::this_thread::sleep_for(1ms);
    loop.stop();
    runner.join();
    CHECK_EQ(total.load(), kThreads * kPer);
    for (auto& v : seen) {
        bool fifo = true;
        for (size_t i = 0; i < v.size(); ++i) fifo = fifo && v[i] == static_cast<int>(i);
        CHECK(fifo);
    }
    CHECK(!loop.in_loop_thread());
}

TEST(loop_stop_from_other_thread_and_rerun) {
    EventLoop loop;
    std::thread t([&] {
        std::this_thread::sleep_for(30ms);
        loop.stop();
    });
    auto t0 = Clock::now();
    loop.run();  // blocks until stop()
    t.join();
    CHECK(Clock::now() - t0 >= 25ms);
    // stop() before run(): run() returns immediately.
    loop.stop();
    loop.run();
    // run_for times out without stop.
    CHECK(!loop.run_for(20ms));
    // And the loop still works.
    bool ran = false;
    loop.post([&] { ran = true; });
    loop.run_for(20ms);
    CHECK(ran);
}

TEST(loop_rearming_zero_timer_does_not_starve) {
    EventLoop loop;
    int ticks = 0;
    bool posted_ran = false;
    std::function<void()> rearm = [&] {
        ++ticks;
        if (!posted_ran) loop.add_timer(0ms, rearm);
    };
    loop.add_timer(0ms, rearm);
    loop.post([&] { posted_ran = true; });
    REQUIRE(run_until(loop, [&] { return posted_ran; }, 2s));
    CHECK(ticks < 100);
}

TEST(loop_callbacks_can_cancel_other_timers) {
    EventLoop loop;
    bool b_fired = false;
    u64 b = 0;
    loop.add_timer(5ms, [&] { loop.cancel_timer(b); });
    b = loop.add_timer(6ms, [&] { b_fired = true; });
    // Ensure both are due in the same iteration.
    std::this_thread::sleep_for(20ms);
    loop.run_for(30ms);
    CHECK(!b_fired);
}

TEST(loop_stats_track_utilisation) {
    EventLoop loop;
    loop.add_timer(10ms, [] {});
    loop.run_for(40ms);
    auto s = loop.stats();
    CHECK(s.loop_iterations > 0);
    CHECK(s.loop_idle_us > 10000);
}
