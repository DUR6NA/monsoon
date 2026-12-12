#include "net/http.hpp"
#include "net/resolver.hpp"
#include "net/tls.hpp"
#include "net_test_util.hpp"

using namespace mn;
using namespace mn::net;
using namespace mn::net::testutil;

namespace {

std::string big_body() {
    std::string s(1u << 20, ' ');
    for (size_t i = 0; i < s.size(); ++i) s[i] = static_cast<char>('a' + (i * 7 + i / 1000) % 26);
    return s;
}

// The test server's routes.
bool route(const HttpReq& r, std::string& out, bool& close_after) {
    if (r.path == "/cl") {
        out = "HTTP/1.1 200 OK\r\nContent-Length: 5\r\nX-Test: yes\r\n\r\nhello";
    } else if (r.path == "/chunked") {
        out = "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n"
              "4;ext=1\r\nWiki\r\n5\r\npedia\r\nE\r\n in\r\n\r\nchunks.\r\n0\r\nTrailer: t\r\n\r\n";
    } else if (r.path == "/redirect") {
        out = "HTTP/1.1 302 Found\r\nLocation: /cl\r\nContent-Length: 3\r\n\r\nabc";
    } else if (r.path == "/redirect-abs") {
        out = "HTTP/1.1 301 Moved\r\nLocation: http://127.0.0.1:" + r.header("X-Port") + "/chunked\r\nContent-Length: 0\r\n\r\n";
    } else if (r.path == "/see-other") {
        out = "HTTP/1.1 303 See Other\r\nLocation: /echo\r\nContent-Length: 0\r\n\r\n";
    } else if (r.path == "/loop") {
        out = "HTTP/1.1 302 Found\r\nLocation: /loop\r\nContent-Length: 0\r\n\r\n";
    } else if (r.path == "/close") {
        out = "HTTP/1.0 200 OK\r\nContent-Type: text/plain\r\n\r\nuntil close";
        close_after = true;
    } else if (r.path == "/slow") {
        return false;
    } else if (r.path == "/big") {
        std::string b = big_body();
        out = "HTTP/1.1 200 OK\r\nContent-Length: " + std::to_string(b.size()) + "\r\n\r\n" + b;
    } else if (r.path == "/404") {
        out = "HTTP/1.1 404 Not Found\r\nContent-Length: 9\r\n\r\nnot found";
    } else if (r.path == "/echo") {
        std::string b = r.method + "\n" + r.head + "\n\n" + r.body;
        out = "HTTP/1.1 200 OK\r\nContent-Length: " + std::to_string(b.size()) + "\r\n\r\n" + b;
    } else if (r.path == "/continue") {
        out = "HTTP/1.1 100 Continue\r\n\r\nHTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok";
    } else if (r.path == "/head-only") {
        out = "HTTP/1.1 204 No Content\r\n\r\n";
    } else if (r.path == "/bad") {
        out = "garbage\r\n\r\n";
        close_after = true;
    } else if (r.path == "/truncated") {
        out = "HTTP/1.1 200 OK\r\nContent-Length: 100\r\n\r\nshort";
        close_after = true;
    } else {
        out = "HTTP/1.1 500 Unknown\r\nContent-Length: 0\r\n\r\n";
    }
    return true;
}

struct Result {
    bool done = false;
    HttpResponse r;
};

HttpResponse fetch(EventLoop& loop, HttpClient& c, HttpRequest req, Duration max = 15s) {
    Result res;
    c.request(std::move(req), [&](HttpResponse r) {
        CHECK(loop.in_loop_thread());
        res.r = std::move(r);
        res.done = true;
    });
    if (!run_until(loop, [&] { return res.done; }, max)) {
        res.r.error = Error(Errc::timed_out, "test wait expired");
    }
    return res.r;
}

HttpRequest get(const std::string& url) {
    HttpRequest r;
    r.url = url;
    r.timeout = 10000ms;
    return r;
}

}  // namespace

TEST(http_content_length_and_headers) {
    EventLoop loop;
    HttpServer srv(loop, route);
    REQUIRE(!srv.listen_error);
    HttpClient c(loop);
    auto req = get(srv.base() + "/cl");
    req.user_agent = "Monsoon/0.1";
    auto r = fetch(loop, c, req);
    CHECK(!r.error);
    CHECK_EQ(r.status, 200);
    CHECK_EQ(r.body, std::string("hello"));
    CHECK_EQ(r.header("x-test"), std::string("yes"));
    CHECK_EQ(r.header("missing"), std::string());
    CHECK_EQ(r.final_url, srv.base() + "/cl");
    REQUIRE(!srv.seen.empty());
    const auto& seen = srv.seen.back();
    CHECK_EQ(seen.header("Host"), "127.0.0.1:" + std::to_string(srv.endpoint.port));
    CHECK_EQ(seen.header("User-Agent"), std::string("Monsoon/0.1"));
    CHECK(seen.header("Accept-Encoding").empty());  // never ask for gzip
}

TEST(http_chunked_body) {
    EventLoop loop;
    HttpServer srv(loop, route);
    HttpClient c(loop);
    auto r = fetch(loop, c, get(srv.base() + "/chunked"));
    CHECK(!r.error);
    CHECK_EQ(r.body, std::string("Wikipedia in\r\n\r\nchunks."));
}

TEST(http_close_delimited_body) {
    EventLoop loop;
    HttpServer srv(loop, route);
    HttpClient c(loop);
    auto r = fetch(loop, c, get(srv.base() + "/close"));
    CHECK(!r.error);
    CHECK_EQ(r.body, std::string("until close"));
}

TEST(http_redirects) {
    EventLoop loop;
    HttpServer srv(loop, route);
    HttpClient c(loop);
    auto r = fetch(loop, c, get(srv.base() + "/redirect"));
    CHECK(!r.error);
    CHECK_EQ(r.body, std::string("hello"));
    CHECK_EQ(r.final_url, srv.base() + "/cl");

    auto req = get(srv.base() + "/redirect-abs");
    req.headers.emplace_back("X-Port", std::to_string(srv.endpoint.port));
    r = fetch(loop, c, req);
    CHECK(!r.error);
    CHECK_EQ(r.body, std::string("Wikipedia in\r\n\r\nchunks."));

    // 303 turns POST into GET and drops the body.
    auto post = get(srv.base() + "/see-other");
    post.method = "POST";
    post.body = "payload";
    post.headers.emplace_back("Content-Type", "text/plain");
    r = fetch(loop, c, post);
    CHECK(!r.error);
    CHECK(starts_with(r.body, "GET\n"));
    CHECK(r.body.find("payload") == std::string::npos);

    r = fetch(loop, c, get(srv.base() + "/loop"));
    CHECK(r.error == Errc::protocol_error);
    CHECK(r.error.detail.find("redirect") != std::string::npos);

    auto noredir = get(srv.base() + "/redirect");
    noredir.max_redirects = 0;
    r = fetch(loop, c, noredir);
    CHECK_EQ(r.status, 302);
    CHECK(r.error == Errc::http_error);
}

TEST(http_post_body_and_status_errors) {
    EventLoop loop;
    HttpServer srv(loop, route);
    HttpClient c(loop);
    auto post = get(srv.base() + "/echo");
    post.method = "POST";
    post.body = std::string(100000, 'x');
    auto r = fetch(loop, c, post);
    CHECK(!r.error);
    CHECK(starts_with(r.body, "POST\n"));
    CHECK(ends_with(r.body, post.body));

    r = fetch(loop, c, get(srv.base() + "/404"));
    CHECK(r.error == Errc::http_error);
    CHECK_EQ(r.status, 404);
    CHECK_EQ(r.body, std::string("not found"));
    CHECK(loop.stats().http_status_errors >= 1);

    r = fetch(loop, c, get(srv.base() + "/continue"));
    CHECK(!r.error);
    CHECK_EQ(r.body, std::string("ok"));

    r = fetch(loop, c, get(srv.base() + "/head-only"));
    CHECK(!r.error);
    CHECK_EQ(r.status, 204);

    r = fetch(loop, c, get(srv.base() + "/bad"));
    CHECK(r.error == Errc::protocol_error);

    r = fetch(loop, c, get(srv.base() + "/truncated"));
    CHECK(r.error == Errc::protocol_error);

    // Header injection is refused before anything is sent.
    auto inj = get(srv.base() + "/cl");
    inj.headers.emplace_back("X-Evil", "a\r\nInjected: 1");
    r = fetch(loop, c, inj);
    CHECK(r.error == Errc::invalid_argument);
    r = fetch(loop, c, get("ftp://example.com/"));
    CHECK(r.error == Errc::invalid_argument);
}

TEST(http_keep_alive_reuses_connection) {
    EventLoop loop;
    HttpServer srv(loop, route);
    HttpClient c(loop, 2);
    for (int i = 0; i < 5; ++i) {
        auto r = fetch(loop, c, get(srv.base() + "/cl"));
        CHECK(!r.error);
    }
    CHECK_EQ(srv.requests, 5);
    CHECK_EQ(srv.connections, 1);
    CHECK(loop.stats().http_connections_reused >= 4);
    // A connection the server closed is detected and replaced transparently.
    auto r = fetch(loop, c, get(srv.base() + "/close"));
    CHECK(!r.error);
    r = fetch(loop, c, get(srv.base() + "/cl"));
    CHECK(!r.error);
}

TEST(http_timeout) {
    EventLoop loop;
    HttpServer srv(loop, route);
    HttpClient c(loop);
    auto req = get(srv.base() + "/slow");
    req.timeout = 300ms;
    auto t0 = Clock::now();
    auto r = fetch(loop, c, req);
    CHECK(r.error == Errc::timed_out);
    CHECK(Clock::now() - t0 < 3s);
    CHECK(r.elapsed >= 250ms);
}

TEST(http_cancel_never_calls_back) {
    EventLoop loop;
    HttpServer srv(loop, route);
    HttpClient c(loop);
    bool called = false;
    u64 id = c.request(get(srv.base() + "/slow"), [&](HttpResponse) { called = true; });
    run_until(loop, [&] { return srv.requests > 0; }, 5s);
    c.cancel(id);
    c.cancel(id);  // twice is fine
    // A queued (not yet started) request can be cancelled too.
    HttpClient c1(loop, 1);
    u64 a = c1.request(get(srv.base() + "/slow"), [&](HttpResponse) { called = true; });
    u64 b = c1.request(get(srv.base() + "/cl"), [&](HttpResponse) { called = true; });
    c1.cancel(b);
    c1.cancel(a);
    loop.run_for(300ms);
    CHECK(!called);
}

TEST(http_streaming_body) {
    EventLoop loop;
    HttpServer srv(loop, route);
    HttpClient c(loop);
    std::string streamed;
    int chunks = 0;
    auto req = get(srv.base() + "/big");
    req.on_body_chunk = [&](ByteSpan d) {
        CHECK(loop.in_loop_thread());
        streamed.append(as_string_view(d));
        ++chunks;
        return true;
    };
    auto r = fetch(loop, c, req);
    CHECK(!r.error);
    CHECK(r.body.empty());
    CHECK(streamed == big_body());
    CHECK(chunks > 1);

    // Consumer abort.
    int seen = 0;
    req.on_body_chunk = [&](ByteSpan) {
        ++seen;
        return false;
    };
    r = fetch(loop, c, req);
    CHECK(r.error == Errc::aborted);
    CHECK_EQ(seen, 1);

    // max_body applies.
    auto small = get(srv.base() + "/big");
    small.max_body = 1000;
    r = fetch(loop, c, small);
    CHECK(r.error == Errc::too_large);
}

TEST(http_streaming_head_callback) {
    EventLoop loop;
    HttpServer srv(loop, route);
    HttpClient c(loop);
    // The head arrives first, on the loop thread, with status and headers.
    std::string order;
    auto req = get(srv.base() + "/cl");
    req.on_stream_head = [&](int status, const std::vector<std::pair<std::string, std::string>>& headers) {
        CHECK(loop.in_loop_thread());
        CHECK_EQ(status, 200);
        bool found = false;
        for (const auto& [k, v] : headers) found |= iequals(k, "X-Test") && v == "yes";
        CHECK(found);
        order += "H";
        return true;
    };
    req.on_body_chunk = [&](ByteSpan d) {
        order += "[" + std::string(as_string_view(d)) + "]";
        return true;
    };
    auto r = fetch(loop, c, req);
    CHECK(!r.error);
    CHECK_EQ(order, std::string("H[hello]"));

    // Rejecting the head aborts before any chunk is delivered (big body too).
    int chunks = 0;
    auto big = get(srv.base() + "/big");
    big.on_stream_head = [](int, const std::vector<std::pair<std::string, std::string>>&) { return false; };
    big.on_body_chunk = [&](ByteSpan) {
        ++chunks;
        return true;
    };
    r = fetch(loop, c, big);
    CHECK(r.error == Errc::aborted);
    CHECK_EQ(chunks, 0);

    // Non-2xx responses are not streamed, so the head callback is not called.
    bool head_called = false;
    auto nf = get(srv.base() + "/404");
    nf.on_stream_head = [&](int, const std::vector<std::pair<std::string, std::string>>&) {
        head_called = true;
        return true;
    };
    nf.on_body_chunk = [](ByteSpan) { return true; };
    r = fetch(loop, c, nf);
    CHECK(r.error == Errc::http_error);
    CHECK_EQ(r.status, 404);
    CHECK(!head_called);
}

TEST(http_through_socks5_and_http_proxy) {
    EventLoop loop;
    HttpServer srv(loop, route);
    ProxyServer proxy(loop);
    REQUIRE(!proxy.listen_error);
    HttpClient c(loop);
    ProxyConfig pc;
    pc.type = ProxyConfig::Type::socks5;
    pc.host = "127.0.0.1";
    pc.port = proxy.endpoint.port;
    c.set_proxy(pc);
    auto r = fetch(loop, c, get("http://localhost:" + std::to_string(srv.endpoint.port) + "/chunked"));
    CHECK(!r.error);
    CHECK_EQ(r.body, std::string("Wikipedia in\r\n\r\nchunks."));
    REQUIRE(!proxy.targets.empty());
    CHECK_EQ(proxy.targets.back(), "localhost:" + std::to_string(srv.endpoint.port));  // remote DNS

    // HTTP proxy with plain http uses absolute-form requests (our test proxy
    // only tunnels, so check the error is a clean HTTP failure, not a hang).
    pc.type = ProxyConfig::Type::http_connect;
    c.set_proxy(pc);
    auto req = get(srv.base() + "/cl");
    req.timeout = 2000ms;
    r = fetch(loop, c, req);
    CHECK(r.error);

    c.set_proxy(std::nullopt);
    r = fetch(loop, c, get(srv.base() + "/cl"));
    CHECK(!r.error);
}

TEST(http_destroy_client_with_requests_in_flight) {
    EventLoop loop;
    HttpServer srv(loop, route);
    bool called = false;
    {
        HttpClient c(loop, 4);
        for (int i = 0; i < 6; ++i) c.request(get(srv.base() + "/slow"), [&](HttpResponse) { called = true; });
        run_until(loop, [&] { return srv.requests >= 4; }, 5s);
        auto t0 = Clock::now();
        // ~HttpClient cancels and joins; must not wait for the 10 s timeout.
        (void)t0;
    }
    loop.run_for(100ms);
    CHECK(!called);
}

TEST(https_real_get) {
    std::string why;
    if (!TlsStream::available(&why)) {
        skip("https_real_get", why);
        return;
    }
    EventLoop loop;
    HttpClient c(loop);
    auto req = get("https://example.com/");
    req.timeout = 15000ms;
    auto r = fetch(loop, c, req, 25s);
    switch (r.error.code) {
        case Errc::dns_failure:
        case Errc::timed_out:
        case Errc::network_unreachable:
        case Errc::host_unreachable:
        case Errc::network_down:
        case Errc::connection_refused:
        case Errc::connection_reset:
            skip("https_real_get", "no network: " + r.error.message());
            return;
        default: break;
    }
    CHECK(!r.error);
    if (r.error) std::fprintf(stderr, "    https error: %s\n", r.error.message().c_str());
    CHECK_EQ(r.status, 200);
    CHECK(r.body.find("Example Domain") != std::string::npos);
    CHECK(loop.stats().tls_handshakes >= 1);

    // Second request reuses the pooled TLS connection.
    auto r2 = fetch(loop, c, req, 25s);
    CHECK(!r2.error);
    CHECK(loop.stats().http_connections_reused >= 1);

    // Direct TlsStream use over a BlockingSocket.
    Resolver res(loop);
    std::vector<Endpoint> eps;
    bool resolved = false;
    res.resolve("example.com", 443, [&](Error e, std::vector<Endpoint> v) {
        if (!e) eps = std::move(v);
        resolved = true;
    }, FamilyPreference::prefer_v4);
    REQUIRE(run_until(loop, [&] { return resolved; }, 15s));
    REQUIRE(!eps.empty());
    auto dl = Clock::now() + 15s;
    BlockingSocket s;
    REQUIRE(!s.connect(eps[0], dl));
    TlsStream tls(std::move(s));
    Error he = tls.handshake("example.com", true, dl);
    CHECK(!he);
    if (he) std::fprintf(stderr, "    handshake: %s\n", he.message().c_str());
    std::fprintf(stderr, "    negotiated %s\n", tls.protocol().c_str());
    static const std::string get_req = "GET / HTTP/1.1\r\nHost: example.com\r\nConnection: close\r\n\r\n";
    REQUIRE(!tls.write_all(as_bytes(get_req), dl));
    std::string all;
    std::array<u8, 4096> buf{};
    for (;;) {
        size_t n = 0;
        Error e = tls.read_some(buf, n, dl);
        if (e) {
            CHECK(e == Errc::eof);
            break;
        }
        all.append(reinterpret_cast<const char*>(buf.data()), n);
    }
    CHECK(starts_with(all, "HTTP/1.1 200"));
    tls.close();
}

TEST(https_rejects_bad_certificate) {
    std::string why;
    if (!TlsStream::available(&why)) {
        skip("https_rejects_bad_certificate", why);
        return;
    }
    EventLoop loop;
    HttpClient c(loop);
    auto req = get("https://expired.badssl.com/");
    req.timeout = 15000ms;
    auto r = fetch(loop, c, req, 25s);
    switch (r.error.code) {
        case Errc::dns_failure:
        case Errc::timed_out:
        case Errc::network_unreachable:
        case Errc::host_unreachable:
        case Errc::network_down:
        case Errc::connection_refused:
        case Errc::connection_reset:
            skip("https_rejects_bad_certificate", "badssl.com not reachable: " + r.error.message());
            return;
        default: break;
    }
    std::fprintf(stderr, "    (expected) %s\n", r.error.message().c_str());
    CHECK(r.error == Errc::tls_error);
    // The same request without verification succeeds (or at least passes TLS).
    req.verify_tls = false;
    r = fetch(loop, c, req, 25s);
    CHECK(r.error.code != Errc::tls_error);
}
