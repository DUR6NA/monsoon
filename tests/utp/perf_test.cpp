// Throughput, loss recovery and LEDBAT behaviour in the simulator. Prints the
// numbers it measures.
#include <cmath>

#include "harness.hpp"

using namespace mn;
using namespace mn::utp;
using namespace mn::utp::test;

namespace {

// 20 Mbit/s, 50 ms RTT, 500 ms of buffer (bufferbloat, so LEDBAT can sit at its
// target without tail drops).
sim::LinkConfig wan(double loss = 0, double reorder = 0, double dup = 0) {
    sim::LinkConfig l;
    l.bandwidth = 20e6 / 8;
    l.delay = 25ms;
    l.queue_bytes = 1'250'000;
    l.loss = loss;
    l.reorder = reorder;
    l.duplicate = dup;
    return l;
}

}  // namespace

TEST(utp_bulk_10mb_no_loss) {
    Pair p(wan());
    auto r = bulk_transfer(p, 10'000'000, 120s);
    report("10MB 20Mbit 0% loss", r);
    CHECK(r.done);
    CHECK(r.intact);
    CHECK(r.rx_close == Errc::eof);
    CHECK(r.mbps > 15.0);
    CHECK_EQ(r.tx.retransmits, u64{0});
}

TEST(utp_bulk_10mb_1pct_loss) {
    Pair p(wan(0.01, 0.01, 0.005));
    auto r = bulk_transfer(p, 10'000'000, 600s);
    report("10MB 20Mbit 1% loss", r);
    CHECK(r.done);
    CHECK(r.intact);
    CHECK(r.rx_close == Errc::eof);
    CHECK(r.tx.fast_retransmits > r.tx.timeouts);
    CHECK(r.mbps > 2.0);
}

TEST(utp_bulk_10mb_5pct_loss) {
    Pair p(wan(0.05, 0.02, 0.01));
    auto r = bulk_transfer(p, 10'000'000, 1200s);
    report("10MB 20Mbit 5% loss", r);
    CHECK(r.done);
    CHECK(r.intact);
    CHECK(r.rx_close == Errc::eof);
    CHECK(r.sender_closed_ok);
    CHECK(r.mbps > 0.5);
}

TEST(utp_bulk_heavy_reordering) {
    sim::LinkConfig l = wan(0.0, 0.3);
    l.reorder_delay = 8ms;
    Pair p(l);
    auto r = bulk_transfer(p, 5'000'000, 300s);
    report("5MB 30% reordered", r);
    CHECK(r.done);
    CHECK(r.intact);
    CHECK(r.rx.out_of_order_packets > 100);
}

TEST(utp_ledbat_holds_target_delay) {
    // An unlimited upload: LEDBAT must fill the link while keeping the
    // bottleneck queue near the 100 ms target.
    sim::LinkConfig l;
    l.bandwidth = 10e6 / 8;
    l.delay = 20ms;
    l.queue_bytes = 1'000'000;  // 800 ms of buffer
    Pair p(l);
    auto src = std::make_shared<Source>();
    src->total = ~u64{0} >> 1;
    p.on_accept = [](std::shared_ptr<Stream> s) { s->set_handlers([](ByteSpan) {}, nullptr, nullptr); };
    REQUIRE(p.connect());
    src->s = p.sa;
    p.sa->set_handlers(nullptr, [src] { src->pump(); }, nullptr);
    src->pump();
    p.ca->flush(p.net.now);

    p.net.run_for(10s);  // slow start and convergence
    auto& st = p.net.stats(kA.addr, kB.addr);
    const u64 b0 = st.bytes_delivered;
    st.reset_qdelay();
    double delay_sum = 0, their_sum = 0;
    int samples = 0;
    for (int i = 0; i < 40; ++i) {
        p.net.run_for(500ms);
        delay_sum += ms(p.sa->stats().our_delay);
        their_sum += ms(p.sb->stats().their_delay);  // the receiver's view of the same queue
        ++samples;
    }
    const double rate = mbit(static_cast<double>(st.bytes_delivered - b0), 20.0);
    const double qd = st.avg_qdelay_ms();
    const auto tx = p.sa->stats();
    std::fprintf(stderr,
                 "    LEDBAT alone, 10 Mbit/s, 40 ms base RTT: %.2f Mbit/s, bottleneck queue avg %.1f ms "
                 "(max %.1f), sender our_delay avg %.1f ms, receiver their_delay avg %.1f ms, cwnd %zu, rtt %.1f ms\n",
                 rate, qd, st.qdelay_max_s * 1000, delay_sum / samples, their_sum / samples, tx.cwnd, ms(tx.rtt));
    CHECK(rate > 9.0);
    CHECK(qd > 50 && qd < 130);
    CHECK(std::abs(delay_sum / samples - qd) < 30);
    CHECK(std::abs(their_sum / samples - qd) < 30);
    CHECK_EQ(tx.timeouts, u64{0});
    CHECK(tx.send_limit == SendLimit::congestion_window || tx.send_limit == SendLimit::pacing);
    src->s.reset();
}

TEST(utp_ledbat_yields_to_loss_based_flow) {
    sim::LinkConfig l;
    l.bandwidth = 10e6 / 8;
    l.delay = 20ms;
    l.queue_bytes = 500'000;  // 400 ms of buffer
    Pair p(l);
    auto src = std::make_shared<Source>();
    src->total = ~u64{0} >> 1;
    p.on_accept = [](std::shared_ptr<Stream> s) { s->set_handlers([](ByteSpan) {}, nullptr, nullptr); };
    REQUIRE(p.connect());
    src->s = p.sa;
    p.sa->set_handlers(nullptr, [src] { src->pump(); }, nullptr);
    src->pump();
    p.ca->flush(p.net.now);
    p.net.run_for(10s);
    const u64 utp_alone0 = p.sa->stats().bytes_sent;
    p.net.run_for(5s);
    const double utp_alone = mbit(static_cast<double>(p.sa->stats().bytes_sent - utp_alone0), 5.0);

    // A TCP-like flow between the same hosts shares the bottleneck.
    sim::RenoFlow reno(p.net, Endpoint{kA.addr, 7000}, Endpoint{kB.addr, 7001});
    reno.start();
    p.net.run_for(20s);  // let it converge
    const u64 u0 = p.sa->stats().bytes_sent;
    const u64 r0 = reno.acked_bytes;
    p.net.run_for(30s);
    const double u = mbit(static_cast<double>(p.sa->stats().bytes_sent - u0), 30.0);
    const double r = mbit(static_cast<double>(reno.acked_bytes - r0), 30.0);
    const auto tx = p.sa->stats();
    std::fprintf(stderr,
                 "    alone: uTP %.2f Mbit/s; shared with loss-based flow: uTP %.2f Mbit/s, Reno %.2f Mbit/s "
                 "(uTP share %.1f%%), uTP our_delay %.0f ms, cwnd %zu\n",
                 utp_alone, u, r, 100 * u / (u + r), ms(tx.our_delay), tx.cwnd);
    CHECK(utp_alone > 9.0);
    CHECK(u / (u + r) < 0.2);
    CHECK(u + r > 8.0);  // the link stays busy
    CHECK(p.sa->is_connected());

    // When the competing flow stops, uTP takes the link back.
    reno.stop();
    p.net.run_for(30s);
    const u64 u1 = p.sa->stats().bytes_sent;
    p.net.run_for(10s);
    const double after = mbit(static_cast<double>(p.sa->stats().bytes_sent - u1), 10.0);
    std::fprintf(stderr, "    after the loss-based flow stops: uTP %.2f Mbit/s\n", after);
    CHECK(after > 8.0);
    src->s.reset();
}

TEST(utp_ledbat_survives_peer_clock_step) {
    // The receiver's clock steps forward 600 ms mid-transfer (wall-clock
    // timestamps + NTP). Every later delay sample is 600 ms higher, which the
    // rolling base would keep for minutes; on a 300 ms RTT path the old
    // "delay <= RTT" clamp would still read 300 ms and choke the upload.
    sim::LinkConfig l;
    l.bandwidth = 10e6 / 8;
    l.delay = 150ms;
    l.queue_bytes = 1'000'000;
    Pair p(l);
    auto src = std::make_shared<Source>();
    src->total = ~u64{0} >> 1;
    p.on_accept = [](std::shared_ptr<Stream> s) { s->set_handlers([](ByteSpan) {}, nullptr, nullptr); };
    REQUIRE(p.connect());
    src->s = p.sa;
    p.sa->set_handlers(nullptr, [src] { src->pump(); }, nullptr);
    src->pump();
    p.ca->flush(p.net.now);
    p.net.run_for(20s);
    const u64 before0 = p.sa->stats().bytes_sent;
    p.net.run_for(10s);
    const double before = mbit(static_cast<double>(p.sa->stats().bytes_sent - before0), 10.0);

    p.net.set_clock_offset(kB, 600ms);
    p.net.run_for(5s);
    const u64 after0 = p.sa->stats().bytes_sent;
    double max_delay = 0;
    for (int i = 0; i < 20; ++i) {
        p.net.run_for(500ms);
        max_delay = std::max(max_delay, ms(p.sa->stats().our_delay));
    }
    const double after = mbit(static_cast<double>(p.sa->stats().bytes_sent - after0), 10.0);
    std::fprintf(stderr, "    peer clock step +600 ms: %.2f Mbit/s before, %.2f after, max our_delay after %.0f ms\n",
                 before, after, max_delay);
    CHECK(before > 9.0);
    CHECK(after > 8.5);
    CHECK(max_delay < 160);
    src->s.reset();
}
