#include <cstring>
#include <thread>

#include "base/random.hpp"
#include "net/proxy.hpp"
#include "net_test_util.hpp"

using namespace mn;
using namespace mn::net;
using namespace mn::net::testutil;

namespace {

Bytes pattern(size_t n, u32 seed) {
    Bytes b(n);
    u32 x = seed * 2654435761u + 1;
    for (auto& v : b) {
        x ^= x << 13;
        x ^= x >> 17;
        x ^= x << 5;
        v = static_cast<u8>(x);
    }
    return b;
}

// Writes `data`, reads back the same amount, reports via `done`.
struct EchoClient {
    std::unique_ptr<TcpSocket> s;
    Bytes data, got;
    std::array<u8, 8192> buf{};
    Error error;
    bool finished = false;
    void start(const Endpoint& ep, ConnectOptions opts = {}) {
        s->connect(ep, [this](Error e) {
            if (e) return fail(e);
            s->write(data, [this](Error we, size_t n) {
                if (we) return fail(we);
                if (n != data.size()) return fail(Error(Errc::other, "short write"));
            });
            read();
        }, std::move(opts));
    }
    void read() {
        s->read_some(buf, [this](Error e, size_t n) {
            if (e) return fail(e);
            got.insert(got.end(), buf.begin(), buf.begin() + static_cast<std::ptrdiff_t>(n));
            if (got.size() >= data.size()) {
                finished = true;
                return;
            }
            read();
        });
    }
    void fail(Error e) {
        error = std::move(e);
        finished = true;
    }
};

}  // namespace

TEST(tcp_echo_large_transfer) {
    EventLoop loop;
    EchoServer server(loop);
    REQUIRE(!server.listen_error);
    EchoClient c;
    c.s = std::make_unique<TcpSocket>(loop);
    c.s->set_nodelay(true);
    c.data = pattern(4u << 20, 1);
    c.start(server.endpoint);
    REQUIRE(run_until(loop, [&] { return c.finished; }, 20s));
    CHECK(!c.error);
    CHECK(c.got == c.data);
    CHECK(c.s->is_connected());
    auto le = c.s->local_endpoint();
    auto re = c.s->remote_endpoint();
    REQUIRE(le && re);
    CHECK(le->addr.is_loopback());
    CHECK_EQ(*re, server.endpoint);
    auto st = loop.stats();
    CHECK(st.tcp_connect_attempts >= 1);
    CHECK(st.tcp_connect_successes >= 1);
    CHECK(st.tcp_accepted >= 1);
    CHECK(st.tcp_bytes_out >= 2 * c.data.size());  // client + server
    CHECK(st.tcp_bytes_in >= 2 * c.data.size());
    CHECK(st.tcp_sockets_open >= 2);
    CHECK_EQ(st.tcp_listeners_open, u64(1));
}

TEST(tcp_echo_ipv6_loopback) {
    EventLoop loop;
    EchoServer server(loop, IpAddress::loopback_v6());
    if (server.listen_error) {
        skip("tcp_echo_ipv6_loopback", "no IPv6 loopback: " + server.listen_error.message());
        return;
    }
    EchoClient c;
    c.s = std::make_unique<TcpSocket>(loop);
    c.data = pattern(100000, 2);
    c.start(server.endpoint);
    REQUIRE(run_until(loop, [&] { return c.finished; }, 10s));
    CHECK(!c.error);
    CHECK(c.got == c.data);
}

TEST(tcp_many_concurrent_connections) {
    EventLoop loop;
    EchoServer server(loop);
    REQUIRE(!server.listen_error);
    constexpr int kN = 200;
    std::vector<std::unique_ptr<EchoClient>> cs;
    for (int i = 0; i < kN; ++i) {
        auto c = std::make_unique<EchoClient>();
        c->s = std::make_unique<TcpSocket>(loop);
        c->data = pattern(4096 + static_cast<size_t>(i) * 37, static_cast<u32>(i));
        c->start(server.endpoint);
        cs.push_back(std::move(c));
    }
    REQUIRE(run_until(loop, [&] {
        for (auto& c : cs)
            if (!c->finished) return false;
        return true;
    }, 30s));
    int ok = 0;
    for (auto& c : cs) ok += (!c->error && c->got == c->data) ? 1 : 0;
    CHECK_EQ(ok, kN);
    CHECK_EQ(server.accepted, kN);
}

TEST(tcp_eof_when_peer_closes) {
    EventLoop loop;
    TcpListener l(loop);
    REQUIRE(!l.listen(Endpoint(IpAddress::loopback_v4(), 0)));
    std::unique_ptr<TcpSocket> server_side;
    l.accept([&](Error e, std::unique_ptr<TcpSocket> s) {
        REQUIRE(!e);
        server_side = std::move(s);
        static const std::string msg = "bye";
        server_side->write(as_bytes(msg), [&](Error, size_t) { server_side->close(); });
    });
    TcpSocket c(loop);
    std::array<u8, 64> buf{};
    std::string got;
    Error final;
    bool done = false;
    std::function<void()> rd = [&] {
        c.read_some(buf, [&](Error e, size_t n) {
            if (e) {
                final = e;
                done = true;
                return;
            }
            got.append(reinterpret_cast<const char*>(buf.data()), n);
            rd();
        });
    };
    c.connect(*l.local_endpoint(), [&](Error e) {
        REQUIRE(!e);
        rd();
    });
    REQUIRE(run_until(loop, [&] { return done; }, 5s));
    CHECK_EQ(got, std::string("bye"));
    CHECK(final == Errc::eof);
}

TEST(tcp_close_aborts_pending_ops_asynchronously) {
    EventLoop loop;
    EchoServer server(loop);
    REQUIRE(!server.listen_error);
    TcpSocket c(loop);
    bool connected = false;
    c.connect(server.endpoint, [&](Error e) { connected = !e; });
    REQUIRE(run_until(loop, [&] { return connected; }, 5s));

    std::array<u8, 64> buf{};
    bool read_cb = false, in_close = false, reentrant = false;
    Error read_err;
    c.read_some(buf, [&](Error e, size_t) {
        read_cb = true;
        read_err = e;
        reentrant = in_close;
    });
    loop.run_for(10ms);  // read is now pending in the OS
    in_close = true;
    c.close();
    in_close = false;
    CHECK(!read_cb);  // posted, not invoked inside close()
    CHECK(!c.is_open());
    REQUIRE(run_until(loop, [&] { return read_cb; }, 2s));
    CHECK(read_err == Errc::aborted);
    CHECK(!reentrant);

    // Operations on a closed socket fail with aborted, asynchronously.
    bool w_cb = false;
    Error w_err;
    static const std::string x = "x";
    c.write(as_bytes(x), [&](Error e, size_t) {
        w_cb = true;
        w_err = e;
    });
    CHECK(!w_cb);
    REQUIRE(run_until(loop, [&] { return w_cb; }, 2s));
    CHECK(w_err == Errc::aborted);
}

TEST(tcp_close_aborts_pending_connect) {
    EventLoop loop;
    // 192.0.2.1 (TEST-NET-1) normally blackholes; if it fails fast the test
    // still checks that a callback arrives exactly once.
    TcpSocket c(loop);
    int calls = 0;
    Error err;
    c.connect(Endpoint(IpAddress::v4(192, 0, 2, 1), 9), [&](Error e) {
        ++calls;
        err = e;
    });
    loop.run_for(20ms);
    if (calls == 0) {
        c.close();
        CHECK_EQ(calls, 0);
        REQUIRE(run_until(loop, [&] { return calls > 0; }, 2s));
        CHECK(err == Errc::aborted);
    }
    loop.run_for(20ms);
    CHECK_EQ(calls, 1);
}

TEST(tcp_destroy_with_pending_ops_never_calls_back) {
    EventLoop loop;
    // A server that accepts and then never reads or writes, so the client's
    // read stays pending and a big write cannot complete.
    TcpListener l(loop);
    REQUIRE(!l.listen(Endpoint(IpAddress::loopback_v4(), 0)));
    std::vector<std::unique_ptr<TcpSocket>> held;
    std::function<void()> acc = [&] {
        l.accept([&](Error e, std::unique_ptr<TcpSocket> s) {
            if (e) return;
            s->set_buffer_sizes(16 * 1024, 16 * 1024);
            held.push_back(std::move(s));
            acc();
        });
    };
    acc();
    const Endpoint ep = *l.local_endpoint();
    bool any_callback = false;  // a callback ran after its socket was destroyed
    {
        auto c = std::make_unique<TcpSocket>(loop);
        c->set_buffer_sizes(16 * 1024, 16 * 1024);
        bool connected = false;
        c->connect(ep, [&](Error e) { connected = !e; });
        REQUIRE(run_until(loop, [&] { return connected; }, 5s));
        bool destroyed = false, read_done = false;
        auto buf = std::make_unique<std::array<u8, 64>>();
        c->read_some(*buf, [&](Error, size_t) {
            read_done = true;
            any_callback = any_callback || destroyed;
        });
        // Windows may accept even a huge loopback write while the peer is not
        // reading, so the write may or may not still be pending here.
        auto big = std::make_unique<Bytes>(pattern(32u << 20, 9));
        c->write(*big, [&](Error, size_t) { any_callback = any_callback || destroyed; });
        loop.run_for(20ms);
        CHECK(!read_done);  // the read really is pending
        destroyed = true;
        c.reset();  // destroy with read (and maybe write) outstanding
        buf.reset();
        big.reset();
    }
    {
        // Destroy right after starting a connect.
        auto c = std::make_unique<TcpSocket>(loop);
        c->connect(ep, [&](Error) { any_callback = true; });
        c.reset();
    }
    {
        // Destroy after close(): the posted aborts must not run either.
        auto c = std::make_unique<TcpSocket>(loop);
        c->connect(ep, [&](Error) { any_callback = true; });
        c->close();
        c.reset();
    }
    {
        // Destroy after the connect completed but before its callback ran.
        auto c = std::make_unique<TcpSocket>(loop);
        c->connect(ep, [&](Error) { any_callback = true; });
        auto end = Clock::now() + 50ms;
        while (Clock::now() < end) std::this_thread::sleep_for(1ms);
        c.reset();
    }
    loop.run_for(200ms);
    CHECK(!any_callback);
    CHECK_EQ(loop.stats().tcp_sockets_open, static_cast<u64>(held.size()));
}

TEST(tcp_destroy_socket_inside_its_callback) {
    EventLoop loop;
    EchoServer server(loop);
    REQUIRE(!server.listen_error);
    auto c = std::make_unique<TcpSocket>(loop);
    bool done = false, second = false;
    std::array<u8, 16> buf{};
    static const std::string msg = "ping";
    c->connect(server.endpoint, [&](Error e) {
        REQUIRE(!e);
        c->write(as_bytes(msg), [&](Error, size_t) {});
        c->read_some(buf, [&](Error, size_t) {
            c.reset();  // destroy from inside our own read callback
            done = true;
        });
    });
    REQUIRE(run_until(loop, [&] { return done; }, 5s));
    loop.run_for(50ms);
    CHECK(!c);
    CHECK(!second);
}

TEST(tcp_connect_refused_is_counted) {
    EventLoop loop;
    // Grab a free port, then close the listener so nothing listens there.
    Endpoint ep;
    {
        TcpListener l(loop);
        REQUIRE(!l.listen(Endpoint(IpAddress::loopback_v4(), 0)));
        ep = *l.local_endpoint();
    }
    TcpSocket c(loop);
    Error err;
    bool done = false;
    c.connect(ep, [&](Error e) {
        err = e;
        done = true;
    });
    REQUIRE(run_until(loop, [&] { return done; }, 10s));
    CHECK(err == Errc::connection_refused);
    CHECK(!c.is_open());
    auto s = loop.stats();
    CHECK_EQ(s.tcp_connect_failures, u64(1));
    CHECK_EQ(s.tcp_connect_failures_by_errc[errc_index(Errc::connection_refused)], u64(1));
    CHECK_EQ(s.tcp_sockets_open, u64(0));
    // The socket is single-use.
    bool again = false;
    Error again_err;
    c.connect(ep, [&](Error e) {
        again = true;
        again_err = e;
    });
    REQUIRE(run_until(loop, [&] { return again; }, 2s));
    CHECK(again_err == Errc::invalid_argument);
}

TEST(tcp_misuse_is_reported_not_crashing) {
    EventLoop loop;
    EchoServer server(loop);
    TcpSocket c(loop);
    std::array<u8, 8> buf{};
    Error e1;
    bool cb1 = false;
    c.read_some(buf, [&](Error e, size_t) {
        cb1 = true;
        e1 = e;
    });  // not connected
    REQUIRE(run_until(loop, [&] { return cb1; }, 2s));
    CHECK(e1 == Errc::invalid_argument);

    bool connected = false;
    TcpSocket d(loop);
    d.connect(server.endpoint, [&](Error e) { connected = !e; });
    REQUIRE(run_until(loop, [&] { return connected; }, 5s));
    int first = 0, second = 0;
    Error second_err;
    d.read_some(buf, [&](Error, size_t) { ++first; });
    d.read_some(buf, [&](Error e, size_t) {
        ++second;
        second_err = e;
    });
    REQUIRE(run_until(loop, [&] { return second > 0; }, 2s));
    CHECK(second_err == Errc::invalid_argument);
    CHECK_EQ(first, 0);  // the first read is still pending
    d.close();
    REQUIRE(run_until(loop, [&] { return first > 0; }, 2s));
}

TEST(tcp_listener_close_aborts_accept) {
    EventLoop loop;
    TcpListener l(loop);
    REQUIRE(!l.listen(Endpoint(IpAddress::loopback_v4(), 0)));
    bool cb = false;
    Error err;
    l.accept([&](Error e, std::unique_ptr<TcpSocket> s) {
        cb = true;
        err = e;
        CHECK(!s);
    });
    loop.run_for(10ms);
    l.close();
    CHECK(!cb);
    REQUIRE(run_until(loop, [&] { return cb; }, 2s));
    CHECK(err == Errc::aborted);
    CHECK_EQ(loop.stats().tcp_listeners_open, u64(0));
}

TEST(tcp_listener_port_in_use) {
    EventLoop loop;
    TcpListener a(loop), b(loop);
    REQUIRE(!a.listen(Endpoint(IpAddress::loopback_v4(), 0)));
    Error e = b.listen(*a.local_endpoint());
    CHECK(e == Errc::address_in_use);
}

TEST(tcp_hostname_connect_via_resolver) {
    EventLoop loop;
    EchoServer server(loop);
    REQUIRE(!server.listen_error);
    TcpSocket c(loop);
    bool done = false;
    Error err;
    c.connect("localhost", server.endpoint.port, [&](Error e) {
        err = e;
        done = true;
    });
    REQUIRE(run_until(loop, [&] { return done; }, 10s));
    CHECK(!err);  // ::1 may be tried first and refused; 127.0.0.1 must then work
    CHECK(c.is_connected());
}

TEST(tcp_connect_through_socks5_proxy) {
    EventLoop loop;
    EchoServer server(loop);
    ProxyServer proxy(loop);
    REQUIRE(!server.listen_error && !proxy.listen_error);
    ProxyConfig pc;
    pc.type = ProxyConfig::Type::socks5;
    pc.host = "127.0.0.1";
    pc.port = proxy.endpoint.port;
    ConnectOptions opts;
    opts.proxy = pc;

    EchoClient c;
    c.s = std::make_unique<TcpSocket>(loop);
    c.data = pattern(300000, 3);
    c.start(server.endpoint, opts);
    REQUIRE(run_until(loop, [&] { return c.finished; }, 10s));
    CHECK(!c.error);
    CHECK(c.got == c.data);
    CHECK_EQ(proxy.tunnels, 1);
    REQUIRE(!proxy.targets.empty());
    CHECK_EQ(proxy.targets[0], server.endpoint.to_string());
    CHECK(c.s->remote_endpoint() == std::optional<Endpoint>(server.endpoint));

    // With authentication, and the target given by name (remote DNS).
    proxy.require_user = "alice";
    proxy.require_pass = "s3cret";
    pc.user = "alice";
    pc.password = "s3cret";
    opts.proxy = pc;
    TcpSocket d(loop);
    bool done = false;
    Error err;
    d.connect("localhost", server.endpoint.port, [&](Error e) {
        err = e;
        done = true;
    }, opts);
    REQUIRE(run_until(loop, [&] { return done; }, 10s));
    CHECK(!err);
    CHECK_EQ(proxy.targets.back(), "localhost:" + std::to_string(server.endpoint.port));

    // Wrong password: proxy_error, counted.
    pc.password = "nope";
    opts.proxy = pc;
    TcpSocket f(loop);
    done = false;
    f.connect(server.endpoint, [&](Error e) {
        err = e;
        done = true;
    }, opts);
    REQUIRE(run_until(loop, [&] { return done; }, 10s));
    CHECK(err == Errc::proxy_error);
    CHECK(loop.stats().proxy_handshake_failures >= 1);
}

TEST(tcp_connect_through_http_connect_proxy) {
    EventLoop loop;
    EchoServer server(loop);
    ProxyServer proxy(loop);
    REQUIRE(!server.listen_error && !proxy.listen_error);
    ProxyConfig pc;
    pc.type = ProxyConfig::Type::http_connect;
    pc.host = "localhost";  // proxy host by name exercises the internal resolver
    pc.port = proxy.endpoint.port;
    ConnectOptions opts;
    opts.proxy = pc;
    EchoClient c;
    c.s = std::make_unique<TcpSocket>(loop);
    c.data = pattern(50000, 4);
    c.start(server.endpoint, opts);
    REQUIRE(run_until(loop, [&] { return c.finished; }, 10s));
    CHECK(!c.error);
    CHECK(c.got == c.data);
    CHECK_EQ(proxy.tunnels, 1);
}

TEST(tcp_bind_address_and_buffer_options) {
    EventLoop loop;
    EchoServer server(loop);
    REQUIRE(!server.listen_error);
    TcpSocket c(loop);
    CHECK(!c.set_buffer_sizes(256 * 1024, 256 * 1024));  // deferred until the socket exists
    CHECK(!c.set_nodelay(true));
    ConnectOptions o;
    o.bind_address = IpAddress::loopback_v4();
    bool done = false;
    Error err;
    c.connect(server.endpoint, [&](Error e) {
        err = e;
        done = true;
    }, o);
    REQUIRE(run_until(loop, [&] { return done; }, 5s));
    CHECK(!err);
    CHECK(c.local_endpoint()->addr == IpAddress::loopback_v4());

    // Family mismatch between bind address and destination.
    TcpSocket d(loop);
    o.bind_address = IpAddress::loopback_v6();
    done = false;
    d.connect(server.endpoint, [&](Error e) {
        err = e;
        done = true;
    }, o);
    REQUIRE(run_until(loop, [&] { return done; }, 5s));
    CHECK(err == Errc::invalid_argument);
}
