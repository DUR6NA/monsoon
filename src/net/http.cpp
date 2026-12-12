#include "net/http.hpp"

#include <algorithm>
#include <cstring>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <system_error>
#include <thread>
#include <unordered_map>

#include "base/encoding.hpp"
#include "base/log.hpp"
#include "base/strings.hpp"
#include "base/thread_pool.hpp"
#include "base/url.hpp"
#include "net/detail/loop_core.hpp"
#include "net/event_loop.hpp"
#include "net/tls.hpp"

#ifdef __linux__
#include <pthread.h>
#include <signal.h>
#endif

namespace mn::net {

std::string HttpResponse::header(std::string_view name) const {
    for (const auto& [k, v] : headers)
        if (iequals(k, name)) return v;
    return {};
}

namespace {

constexpr size_t kMaxHeaderBytes = 64 * 1024;
constexpr size_t kMaxHeaderCount = 256;
constexpr size_t kMaxIdlePerKey = 4;
constexpr size_t kMaxIdleTotal = 32;
constexpr auto kIdleTimeout = std::chrono::seconds(30);
constexpr size_t kStreamWindow = 4u << 20;  // streamed bytes in flight to the loop thread
constexpr size_t kRedirectDrainMax = 64 * 1024;
constexpr size_t kReadChunk = 16 * 1024;

// One HTTP(S) connection (plain socket, or TLS over it).
struct Conn {
    BlockingSocket plain;
    std::unique_ptr<TlsStream> tls;
    bool reused = false;

    BlockingSocket& sock() { return tls ? tls->socket() : plain; }
    Error write_all(ByteSpan d, TimePoint dl) { return tls ? tls->write_all(d, dl) : plain.write_all(d, dl); }
    Error read_some(MutByteSpan b, size_t& n, TimePoint dl) {
        return tls ? tls->read_some(b, n, dl) : plain.read_some(b, n, dl);
    }
    bool stale() {
        if (tls && tls->has_buffered_data()) return true;
        return sock().is_stale();
    }
    void close_graceful() {
        if (tls) tls->close();
        else plain.close();
    }
};

struct Pooled {
    std::unique_ptr<Conn> conn;
    TimePoint expires;
};

bool is_token_char(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
           std::string_view("!#$%&'*+-.^_`|~").find(c) != std::string_view::npos;
}

bool valid_token(std::string_view s) {
    if (s.empty()) return false;
    for (char c : s)
        if (!is_token_char(c)) return false;
    return true;
}

bool valid_header_value(std::string_view s) {
    for (char c : s) {
        unsigned char u = static_cast<unsigned char>(c);
        if (u == '\r' || u == '\n' || u == 0) return false;
    }
    return true;
}

// Percent-encodes bytes that may not appear raw in a request target.
std::string sanitize_target(std::string_view t) {
    static const char* hex = "0123456789ABCDEF";
    std::string out;
    out.reserve(t.size());
    for (char c : t) {
        unsigned char u = static_cast<unsigned char>(c);
        if (u <= 0x20 || u >= 0x7F || c == '"' || c == '<' || c == '>' || c == '\\' || c == '^' || c == '`' ||
            c == '{' || c == '|' || c == '}') {
            out += '%';
            out += hex[u >> 4];
            out += hex[u & 15];
        } else {
            out += c;
        }
    }
    return out.empty() ? "/" : out;
}

// http(s) URL with a sane host (no whitespace/control characters that could
// end up in the Host header).
bool usable_url(const std::optional<Url>& u) {
    if (!u || (u->scheme != "http" && u->scheme != "https") || u->host.empty() || u->port == 0) return false;
    for (char c : u->host) {
        unsigned char x = static_cast<unsigned char>(c);
        if (x <= 0x20 || x == 0x7F || c == '/' || c == 0x5C /* backslash */ || c == '@') return false;
    }
    return true;
}

bool idempotent(std::string_view m) {
    return m == "GET" || m == "HEAD" || m == "PUT" || m == "DELETE" || m == "OPTIONS" || m == "TRACE";
}

bool is_redirect(int s) { return s == 301 || s == 302 || s == 303 || s == 307 || s == 308; }

// Buffered reader over a connection.
class Reader {
public:
    Reader(Conn& c, TimePoint dl, std::atomic<u64>& bytes_in) : c_(c), dl_(dl), bytes_in_(bytes_in), buf_(kReadChunk) {}

    size_t buffered() const { return end_ - beg_; }
    ByteSpan peek() const { return ByteSpan(buf_.data() + beg_, end_ - beg_); }
    void consume(size_t n) { beg_ += std::min(n, buffered()); }
    u64 total_read() const { return total_; }

    Error fill() {
        if (beg_ == end_) beg_ = end_ = 0;
        if (end_ == buf_.size()) {
            if (beg_ > 0) {
                std::memmove(buf_.data(), buf_.data() + beg_, end_ - beg_);
                end_ -= beg_;
                beg_ = 0;
            } else {
                buf_.resize(buf_.size() * 2);
            }
        }
        size_t n = 0;
        if (Error e = c_.read_some(MutByteSpan(buf_.data() + end_, buf_.size() - end_), n, dl_)) return e;
        end_ += n;
        total_ += n;
        detail::Counters::add(bytes_in_, n);
        return {};
    }

    // Reads a line (without CRLF / LF). `max` bounds the line length.
    Error read_line(std::string& line, size_t max) {
        line.clear();
        for (;;) {
            ByteSpan p = peek();
            for (size_t i = 0; i < p.size(); ++i) {
                if (p[i] == '\n') {
                    size_t len = i;
                    if (len > 0 && p[len - 1] == '\r') --len;
                    if (len > max) return Error(Errc::protocol_error, "HTTP line too long");
                    line.assign(reinterpret_cast<const char*>(p.data()), len);
                    consume(i + 1);
                    return {};
                }
            }
            if (p.size() > max + 2) return Error(Errc::protocol_error, "HTTP line too long");
            if (Error e = fill()) return e;
        }
    }

private:
    Conn& c_;
    TimePoint dl_;
    std::atomic<u64>& bytes_in_;
    std::vector<u8> buf_;
    size_t beg_ = 0, end_ = 0;
    u64 total_ = 0;
};

struct Head {
    int status = 0;
    int minor = 1;
    std::string reason;
    std::vector<std::pair<std::string, std::string>> headers;
    std::string get(std::string_view name) const {
        for (const auto& [k, v] : headers)
            if (iequals(k, name)) return v;
        return {};
    }
};

Error read_head(Reader& r, Head& h) {
    std::string line;
    size_t total = 0;
    for (;;) {
        if (Error e = r.read_line(line, 8192)) return e;
        total += line.size() + 2;
        if (!line.empty()) break;  // tolerate stray blank lines before the status line
        if (total > 1024) return Error(Errc::protocol_error, "invalid HTTP response");
    }
    if (line.size() < 12 || !starts_with(line, "HTTP/1.") || line[8] != ' ')
        return Error(Errc::protocol_error, "invalid HTTP status line: " + std::string(line.substr(0, 64)));
    h.minor = line[7] == '0' ? 0 : 1;
    auto code = parse_uint(std::string_view(line).substr(9, 3));
    if (!code || *code < 100 || *code > 999) return Error(Errc::protocol_error, "invalid HTTP status code");
    h.status = static_cast<int>(*code);
    h.reason = line.size() > 13 ? std::string(trim(std::string_view(line).substr(13))) : std::string();
    h.headers.clear();
    for (;;) {
        if (Error e = r.read_line(line, 16384)) return e;
        total += line.size() + 2;
        if (total > kMaxHeaderBytes) return Error(Errc::protocol_error, "HTTP response headers too large");
        if (line.empty()) break;
        if ((line[0] == ' ' || line[0] == '\t') && !h.headers.empty()) {  // obsolete line folding
            h.headers.back().second += " ";
            h.headers.back().second += std::string(trim(line));
            continue;
        }
        auto colon = line.find(':');
        if (colon == std::string::npos || colon == 0) continue;  // lenient: ignore garbage lines
        if (h.headers.size() >= kMaxHeaderCount) return Error(Errc::protocol_error, "too many HTTP headers");
        h.headers.emplace_back(std::string(trim(std::string_view(line).substr(0, colon))),
                               std::string(trim(std::string_view(line).substr(colon + 1))));
    }
    return {};
}

struct LookupState {
    std::mutex mu;
    std::condition_variable cv;
    bool done = false;
    detail::LookupResult res;
};

}  // namespace

// ---------------------------------------------------------------------------

struct HttpJob {
    u64 id = 0;
    HttpRequest req;
    HttpClient::Callback cb;
    std::optional<ProxyConfig> proxy;
    std::atomic<bool> cancelled{false};
    std::atomic<bool> consumer_abort{false};
    std::mutex mu;  // guards `active`
    BlockingSocket* active = nullptr;
    std::mutex flow_mu;
    std::condition_variable flow_cv;
    size_t inflight_bytes = 0;

    void set_active(BlockingSocket* s) {
        std::lock_guard lk(mu);
        active = s;
        if (s && (cancelled.load() || consumer_abort.load())) s->interrupt();
    }
    void interrupt() {
        std::lock_guard lk(mu);
        if (active) active->interrupt();
    }
    bool stopped() const { return cancelled.load() || consumer_abort.load(); }
};

struct HttpClient::Shared : std::enable_shared_from_this<HttpClient::Shared> {
    explicit Shared(detail::LoopCore& c) : core(c) {}

    detail::LoopCore& core;
    std::mutex mu;
    std::condition_variable cv;
    std::deque<std::shared_ptr<HttpJob>> queue;
    std::unordered_map<u64, std::shared_ptr<HttpJob>> jobs;  // not yet delivered
    std::vector<std::thread> threads;
    size_t idle = 0;
    size_t max_threads = 8;
    bool stop = false;
    std::optional<ProxyConfig> proxy;
    u64 next_id = 1;
    std::atomic<bool> destroyed{false};

    std::mutex pool_mu;
    std::unordered_map<std::string, std::vector<Pooled>> pool;
    size_t pool_count = 0;

    void worker();
    HttpResponse execute(const std::shared_ptr<HttpJob>& job);
    void deliver(const std::shared_ptr<HttpJob>& job, HttpResponse resp);

    Error lookup(HttpJob& job, const std::string& host, TimePoint dl, std::vector<IpAddress>& out);
    Error open_conn(HttpJob& job, const Url& url, TimePoint dl, std::unique_ptr<Conn>& out);
    std::unique_ptr<Conn> take_pooled(const std::string& key);
    void put_pooled(const std::string& key, std::unique_ptr<Conn> c, Duration idle_for);
    Error stream_chunk(const std::shared_ptr<HttpJob>& job, ByteSpan d, TimePoint dl);
    void stream_head(const std::shared_ptr<HttpJob>& job, const Head& head);
};

// ---------------------------------------------------------------------------
// HttpClient facade

HttpClient::HttpClient(EventLoop& loop, size_t max_concurrent) : s_(std::make_shared<Shared>(loop.core())) {
    detail::ensure_net_init();
    s_->max_threads = max_concurrent == 0 ? 1 : max_concurrent;
}

HttpClient::~HttpClient() {
    s_->destroyed.store(true);
    std::vector<std::thread> threads;
    {
        std::lock_guard lk(s_->mu);
        s_->stop = true;
        for (auto& [id, job] : s_->jobs) {
            job->cancelled.store(true);
            job->interrupt();
            job->flow_cv.notify_all();
        }
        s_->jobs.clear();
        s_->queue.clear();
        threads.swap(s_->threads);
        s_->cv.notify_all();
    }
    for (auto& t : threads) t.join();
    std::lock_guard lk(s_->pool_mu);
    s_->pool.clear();
    s_->pool_count = 0;
}

u64 HttpClient::request(HttpRequest req, Callback cb) {
    auto job = std::make_shared<HttpJob>();
    job->req = std::move(req);
    job->cb = std::move(cb);
    bool failed_to_start = false;
    u64 id;
    {
        std::lock_guard lk(s_->mu);
        id = s_->next_id++;
        job->id = id;
        job->proxy = s_->proxy;
        s_->jobs.emplace(id, job);
        s_->queue.push_back(job);
        if (s_->idle < s_->queue.size() && s_->threads.size() < s_->max_threads) {
            try {
                s_->threads.emplace_back(&Shared::worker, s_.get());
            } catch (const std::system_error&) {
                if (s_->threads.empty()) {
                    s_->queue.pop_back();
                    failed_to_start = true;
                }
            }
        }
        s_->cv.notify_one();
    }
    detail::Counters::add(s_->core.ctr.http_requests);
    if (failed_to_start) {
        HttpResponse r;
        r.error = Error(Errc::other, "cannot start HTTP worker thread");
        r.final_url = job->req.url;
        detail::Counters::add(s_->core.ctr.http_failures);
        s_->deliver(job, std::move(r));
    }
    return id;
}

void HttpClient::cancel(u64 id) {
    std::shared_ptr<HttpJob> job;
    {
        std::lock_guard lk(s_->mu);
        auto it = s_->jobs.find(id);
        if (it == s_->jobs.end()) return;
        job = it->second;
        s_->jobs.erase(it);
        std::erase(s_->queue, job);
    }
    job->cancelled.store(true);
    job->interrupt();
    job->flow_cv.notify_all();
}

void HttpClient::set_proxy(std::optional<ProxyConfig> proxy) {
    std::lock_guard lk(s_->mu);
    if (proxy && !proxy->enabled()) proxy.reset();
    s_->proxy = std::move(proxy);
}

// ---------------------------------------------------------------------------
// Workers

void HttpClient::Shared::worker() {
    set_current_thread_name("mn-http");
#ifdef __linux__
    // Writes to a closed connection must fail with EPIPE, not kill the process.
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, SIGPIPE);
    pthread_sigmask(SIG_BLOCK, &set, nullptr);
#endif
    std::unique_lock lk(mu);
    for (;;) {
        ++idle;
        cv.wait(lk, [&] { return stop || !queue.empty(); });
        --idle;
        if (stop) return;
        std::shared_ptr<HttpJob> job = std::move(queue.front());
        queue.pop_front();
        lk.unlock();
        HttpResponse resp = execute(job);
        if (!job->cancelled.load()) {
            if (resp.error && resp.error.code != Errc::http_error) detail::Counters::add(core.ctr.http_failures);
            if (resp.error.code == Errc::http_error) detail::Counters::add(core.ctr.http_status_errors);
            deliver(job, std::move(resp));
        }
        lk.lock();
    }
}

void HttpClient::Shared::deliver(const std::shared_ptr<HttpJob>& job, HttpResponse resp) {
    auto self = shared_from_this();
    core.post([self, job, resp = std::move(resp)]() mutable {
        if (self->destroyed.load() || job->cancelled.load()) return;
        {
            std::lock_guard lk(self->mu);
            self->jobs.erase(job->id);
        }
        job->cancelled.store(true);  // delivered: a late cancel() is a no-op
        // Chunks are posted before the final result, so a consumer that
        // returned false has been seen by now, even if the worker managed to
        // read the whole body before noticing.
        if (job->consumer_abort.load() && resp.error.code != Errc::aborted) {
            resp.error = Error(Errc::aborted, "aborted by on_body_chunk");
            resp.body.clear();
        }
        auto cb = std::move(job->cb);
        job->cb = nullptr;
        if (cb) cb(std::move(resp));
    });
}

Error HttpClient::Shared::lookup(HttpJob& job, const std::string& host, TimePoint dl, std::vector<IpAddress>& out) {
    const std::string key = detail::dns_cache_key(host, AF_UNSPEC);
    std::string_view h = host;
    if (h.size() >= 2 && h.front() == '[') h = h.substr(1, h.size() - 2);
    if (auto lit = IpAddress::parse(h)) {
        out = {lit->unmapped()};
        return {};
    }
    if (auto c = detail::DnsCache::get(key, Clock::now())) {
        detail::Counters::add(core.ctr.dns_cache_hits);
        if (c->error) return c->error;
        out = c->addrs;
        return {};
    }
    auto st = std::make_shared<LookupState>();
    try {
        std::thread([st, host] {
            detail::LookupResult r = detail::lookup_host(host, AF_UNSPEC);
            std::lock_guard lk(st->mu);
            st->res = std::move(r);
            st->done = true;
            st->cv.notify_all();
        }).detach();
    } catch (const std::system_error&) {
        st->res = detail::lookup_host(host, AF_UNSPEC);
        st->done = true;
    }
    detail::LookupResult res;
    {
        std::unique_lock lk(st->mu);
        while (!st->done) {
            if (job.stopped()) return Error(Errc::aborted, "cancelled");
            if (Clock::now() >= dl) return Error(Errc::timed_out, "DNS lookup of " + host + " timed out");
            st->cv.wait_for(lk, std::chrono::milliseconds(50));
        }
        res = st->res;
    }
    detail::Counters::add(core.ctr.dns_lookups);
    if (res.error) {
        detail::Counters::add(core.ctr.dns_failures);
        res.error.detail = host + ": " + res.error.detail;
    }
    detail::DnsCache::put(key, res, Clock::now());
    if (res.error) return res.error;
    out = std::move(res.addrs);
    return {};
}

std::unique_ptr<Conn> HttpClient::Shared::take_pooled(const std::string& key) {
    std::lock_guard lk(pool_mu);
    auto it = pool.find(key);
    if (it == pool.end()) return nullptr;
    auto now = Clock::now();
    while (!it->second.empty()) {
        Pooled p = std::move(it->second.back());
        it->second.pop_back();
        --pool_count;
        if (p.expires > now && !p.conn->stale()) {
            if (it->second.empty()) pool.erase(it);
            p.conn->reused = true;
            return std::move(p.conn);
        }
    }
    pool.erase(it);
    return nullptr;
}

void HttpClient::Shared::put_pooled(const std::string& key, std::unique_ptr<Conn> c, Duration idle_for) {
    if (destroyed.load()) return;
    std::lock_guard lk(pool_mu);
    auto now = Clock::now();
    // Evict expired connections, then the oldest if still over the limit.
    for (auto it = pool.begin(); it != pool.end();) {
        auto& v = it->second;
        size_t before = v.size();
        std::erase_if(v, [now](const Pooled& p) { return p.expires <= now; });
        pool_count -= before - v.size();
        if (v.empty()) it = pool.erase(it);
        else ++it;
    }
    auto& v = pool[key];
    if (v.size() >= kMaxIdlePerKey) {
        v.erase(v.begin());
        --pool_count;
    }
    if (pool_count >= kMaxIdleTotal) {
        auto oldest = pool.end();
        for (auto it = pool.begin(); it != pool.end(); ++it)
            if (!it->second.empty() &&
                (oldest == pool.end() || it->second.front().expires < oldest->second.front().expires))
                oldest = it;
        if (oldest != pool.end()) {
            oldest->second.erase(oldest->second.begin());
            --pool_count;
        }
    }
    pool[key].push_back(Pooled{std::move(c), now + idle_for});
    ++pool_count;
}

namespace {
// LAN hosts (routers for UPnP, LAN trackers) never go through the proxy; it
// couldn't reach them. Loopback still may (a local proxy can serve local hosts).
bool bypasses_proxy(const std::string& host) {
    std::string h = host;
    if (h.size() >= 2 && h.front() == '[' && h.back() == ']') h = h.substr(1, h.size() - 2);
    auto ip = IpAddress::parse(h);
    return ip && (ip->is_private() || ip->is_link_local());
}
}  // namespace

Error HttpClient::Shared::open_conn(HttpJob& job, const Url& url, TimePoint dl, std::unique_ptr<Conn>& out) {
    const ProxyConfig* px = job.proxy && job.proxy->enabled() && !bypasses_proxy(url.host) ? &*job.proxy : nullptr;
    const bool https = url.scheme == "https";
    auto conn = std::make_unique<Conn>();

    const std::string& chost = px ? px->host : url.host;
    const u16 cport = px ? px->port : url.port;
    std::vector<IpAddress> addrs;
    if (Error e = lookup(job, chost, dl, addrs)) {
        if (px) {
            detail::Counters::add(core.ctr.proxy_failures);
            return Error(Errc::proxy_error, e.sys, "resolving proxy: " + e.message());
        }
        return e;
    }
    if (job.req.bind_address) {
        bool v4 = job.req.bind_address->unmapped().is_v4();
        std::erase_if(addrs, [v4](const IpAddress& a) { return a.is_v4() != v4; });
        if (addrs.empty()) return Error(Errc::address_not_available, chost + " has no address in the bind address family");
    }

    // Try each address; give each a fair share of the remaining time so one
    // dead address (often IPv6) cannot eat the whole timeout.
    Error last;
    bool connected = false;
    for (size_t i = 0; i < addrs.size(); ++i) {
        if (job.stopped()) return Error(Errc::aborted, "cancelled");
        auto now = Clock::now();
        if (now >= dl) return Error(Errc::timed_out, "connecting to " + chost + " timed out");
        auto remaining = dl - now;
        Duration share = remaining / static_cast<int>(addrs.size() - i);
        Duration attempt = std::min<Duration>(remaining, std::max<Duration>(share, std::chrono::seconds(4)));
        conn->plain = BlockingSocket();
        job.set_active(&conn->plain);
        last = conn->plain.connect(Endpoint(addrs[i], cport), now + attempt, job.req.bind_address, job.req.bind_interface);
        if (!last) {
            connected = true;
            break;
        }
        job.set_active(nullptr);
        if (last.code == Errc::aborted) return last;
    }
    if (!connected) {
        job.set_active(nullptr);
        if (px) {
            detail::Counters::add(core.ctr.proxy_failures);
            return Error(Errc::proxy_error, last.sys, "connecting to proxy " + chost + ": " + last.message());
        }
        return last;
    }

    if (px && (px->type == ProxyConfig::Type::socks5 || https)) {
        std::string target = url.host;
        if (px->type == ProxyConfig::Type::socks5 && !px->proxy_hostname_lookups) {
            std::vector<IpAddress> taddrs;
            if (Error e = lookup(job, url.host, dl, taddrs)) {
                job.set_active(nullptr);
                return e;
            }
            target = taddrs.front().to_string();
        }
        ProxyHandshake hs(*px, target, url.port);
        Error he;
        for (int guard = 0; guard < 64 && !he; ++guard) {
            Bytes o = hs.take_output();
            if (!o.empty())
                if ((he = conn->plain.write_all(o, dl))) break;
            if (hs.done() || hs.failed()) break;
            size_t want = hs.bytes_wanted();
            Bytes in(want);
            if ((he = conn->plain.read_exact(in, dl))) break;
            he = hs.feed(in);
        }
        if (!he && !hs.done()) he = Error(Errc::proxy_error, "proxy handshake failed");
        if (he) {
            job.set_active(nullptr);
            if (he.code == Errc::aborted) return he;
            detail::Counters::add(core.ctr.proxy_failures);
            if (he.code == Errc::eof) he = Error(Errc::proxy_error, "proxy closed the connection during the handshake");
            if (he.code != Errc::proxy_error && he.code != Errc::connection_refused &&
                he.code != Errc::host_unreachable && he.code != Errc::network_unreachable && he.code != Errc::timed_out)
                he = Error(Errc::proxy_error, he.sys, he.message());
            return he;
        }
    }

    if (https) {
        std::string why;
        if (!TlsStream::available(&why)) {
            job.set_active(nullptr);
            return Error(Errc::unsupported, "HTTPS unavailable: " + why);
        }
        job.set_active(nullptr);
        conn->tls = std::make_unique<TlsStream>(std::move(conn->plain));
        job.set_active(&conn->tls->socket());
        if (Error e = conn->tls->handshake(url.host, job.req.verify_tls, dl)) {
            job.set_active(nullptr);
            if (e.code != Errc::aborted) detail::Counters::add(core.ctr.tls_failures);
            return e;
        }
        detail::Counters::add(core.ctr.tls_handshakes);
    }
    out = std::move(conn);
    return {};
}

Error HttpClient::Shared::stream_chunk(const std::shared_ptr<HttpJob>& jobp, ByteSpan d, TimePoint dl) {
    HttpJob& job = *jobp;
    {
        std::unique_lock fl(job.flow_mu);
        while (job.inflight_bytes > kStreamWindow) {
            if (job.cancelled.load()) return Error(Errc::aborted, "cancelled");
            if (job.consumer_abort.load()) return Error(Errc::aborted, "aborted by on_body_chunk");
            if (Clock::now() >= dl) return Error(Errc::timed_out, "timed out (body consumer too slow)");
            job.flow_cv.wait_for(fl, std::chrono::milliseconds(50));
        }
        job.inflight_bytes += d.size();
    }
    auto self = shared_from_this();
    core.post([self, jobp, data = Bytes(d.begin(), d.end())] {
        HttpJob& j = *jobp;
        if (!self->destroyed.load() && !j.cancelled.load() && !j.consumer_abort.load() && j.req.on_body_chunk) {
            if (!j.req.on_body_chunk(ByteSpan(data))) {
                j.consumer_abort.store(true);
                j.interrupt();
            }
        }
        {
            std::lock_guard fl(j.flow_mu);
            j.inflight_bytes -= data.size();
        }
        j.flow_cv.notify_all();
    });
    if (job.consumer_abort.load()) return Error(Errc::aborted, "aborted by on_body_chunk");
    return {};
}

void HttpClient::Shared::stream_head(const std::shared_ptr<HttpJob>& jobp, const Head& head) {
    // Posted before any chunk of this response, so a rejection is seen first.
    auto self = shared_from_this();
    core.post([self, jobp, status = head.status, headers = head.headers] {
        HttpJob& j = *jobp;
        if (self->destroyed.load() || j.cancelled.load() || j.consumer_abort.load() || !j.req.on_stream_head) return;
        if (!j.req.on_stream_head(status, headers)) {
            j.consumer_abort.store(true);
            j.interrupt();
            j.flow_cv.notify_all();
        }
    });
}

HttpResponse HttpClient::Shared::execute(const std::shared_ptr<HttpJob>& jobp) {
    HttpJob& job = *jobp;
    const TimePoint start = Clock::now();
    const TimePoint dl = start + job.req.timeout;
    HttpResponse resp;
    resp.final_url = job.req.url;
    auto finish = [&](Error e) {
        job.set_active(nullptr);
        resp.error = std::move(e);
        if (job.cancelled.load() || (job.consumer_abort.load() && resp.error))
            resp.error = Error(Errc::aborted, job.consumer_abort.load() ? "aborted by on_body_chunk" : "cancelled");
        resp.elapsed = std::chrono::duration_cast<Millis>(Clock::now() - start);
        return std::move(resp);
    };

    auto url = Url::parse(job.req.url);
    if (!usable_url(url))
        return finish(Error(Errc::invalid_argument, "unsupported URL: " + job.req.url.substr(0, 200)));
    std::string method = job.req.method.empty() ? std::string("GET") : job.req.method;
    if (!valid_token(method)) return finish(Error(Errc::invalid_argument, "invalid HTTP method"));
    std::vector<std::pair<std::string, std::string>> headers = job.req.headers;
    for (const auto& [k, v] : headers)
        if (!valid_token(k) || !valid_header_value(v))
            return finish(Error(Errc::invalid_argument, "invalid HTTP header: " + k.substr(0, 64)));
    if (!valid_header_value(job.req.user_agent)) return finish(Error(Errc::invalid_argument, "invalid user agent"));
    std::string body = job.req.body;
    int redirects = 0;

    for (;;) {
        resp.final_url = url->to_string();
        resp.status = 0;
        resp.headers.clear();
        resp.body.clear();

        const ProxyConfig* px = job.proxy && job.proxy->enabled() && !bypasses_proxy(url->host) ? &*job.proxy : nullptr;
        const bool https = url->scheme == "https";
        const bool absolute_form = px && px->type == ProxyConfig::Type::http_connect && !https;
        const std::string key = url->scheme + "|" + url->host + "|" + std::to_string(url->port) + "|" +
                                (job.req.bind_address ? job.req.bind_address->to_string() : "") + "|" +
                                job.req.bind_interface + "|" + (px ? px->key() : "") + "|" +
                                (job.req.verify_tls ? "v" : "n");

        // Build the request.
        auto has = [&](std::string_view n) {
            for (const auto& [k, v] : headers)
                if (iequals(k, n)) return true;
            return false;
        };
        std::string req;
        req.reserve(512 + body.size());
        req += method;
        req += ' ';
        req += absolute_form ? sanitize_target(url->scheme + "://" + url->host_header() + url->target())
                             : sanitize_target(url->target());
        req += " HTTP/1.1\r\n";
        if (!has("Host")) req += "Host: " + url->host_header() + "\r\n";
        if (!has("User-Agent") && !job.req.user_agent.empty()) req += "User-Agent: " + job.req.user_agent + "\r\n";
        if (!has("Accept")) req += "Accept: */*\r\n";
        for (const auto& [k, v] : headers) req += k + ": " + v + "\r\n";
        if (!has("Content-Length") && !has("Transfer-Encoding") &&
            (!body.empty() || method == "POST" || method == "PUT" || method == "PATCH"))
            req += "Content-Length: " + std::to_string(body.size()) + "\r\n";
        if (absolute_form && (!px->user.empty() || !px->password.empty()))
            req += "Proxy-Authorization: Basic " + base64_encode(as_bytes(px->user + ":" + px->password)) + "\r\n";
        req += "\r\n";
        req += body;

        // Send it and read the response head, retrying once on a fresh
        // connection if a pooled one turned out to be dead.
        std::unique_ptr<Conn> conn;
        std::unique_ptr<Reader> reader;
        Head head;
        bool may_pool = idempotent(method);
        for (int attempt = 0;; ++attempt) {
            if (job.stopped()) return finish(Error(Errc::aborted, "cancelled"));
            conn.reset();
            if (attempt == 0 && may_pool) conn = take_pooled(key);
            if (conn) {
                detail::Counters::add(core.ctr.http_reused);
                job.set_active(&conn->sock());
            } else if (Error e = open_conn(job, *url, dl, conn)) {
                return finish(e);
            }
            reader = std::make_unique<Reader>(*conn, dl, core.ctr.http_bytes_in);
            Error e = conn->write_all(as_bytes(req), dl);
            if (!e) detail::Counters::add(core.ctr.http_bytes_out, req.size());
            if (!e) e = read_head(*reader, head);
            while (!e && head.status >= 100 && head.status < 200 && head.status != 101) e = read_head(*reader, head);
            if (!e && head.status == 101) e = Error(Errc::protocol_error, "unexpected protocol switch");
            if (!e) break;
            job.set_active(nullptr);
            if (job.stopped()) return finish(Error(Errc::aborted, "cancelled"));
            if (conn->reused && attempt == 0 && reader->total_read() == 0 && e.code != Errc::timed_out) continue;
            if (e.code == Errc::eof) e = Error(Errc::connection_reset, "server closed the connection without a response");
            return finish(e);
        }

        resp.status = head.status;
        resp.headers = head.headers;

        // Body framing.
        const bool no_body = method == "HEAD" || head.status == 204 || head.status == 304;
        std::string te = to_lower(head.get("Transfer-Encoding"));
        std::string cl = head.get("Content-Length");
        bool chunked = false, until_close = false;
        u64 length = 0;
        if (!no_body) {
            if (!te.empty()) {
                // Only "chunked" as the final coding is understood.
                auto comma = te.rfind(',');
                std::string_view last = trim(std::string_view(te).substr(comma == std::string::npos ? 0 : comma + 1));
                if (last != "chunked") return finish(Error(Errc::unsupported, "unsupported transfer coding: " + te));
                chunked = true;
            } else if (!cl.empty()) {
                // Duplicate identical values ("5, 5") are tolerated.
                std::optional<u64> v;
                for (auto part : split(cl, ',')) {
                    auto p = parse_uint(trim(part));
                    if (!p || (v && *v != *p)) return finish(Error(Errc::protocol_error, "invalid Content-Length"));
                    v = p;
                }
                if (!v) return finish(Error(Errc::protocol_error, "invalid Content-Length"));
                length = *v;
            } else {
                until_close = true;
            }
        }
        std::string conn_hdr = to_lower(head.get("Connection"));
        bool keep_alive = head.minor >= 1 ? conn_hdr.find("close") == std::string::npos
                                          : conn_hdr.find("keep-alive") != std::string::npos;
        if (until_close) keep_alive = false;

        // Redirect?
        std::optional<Url> next;
        if (is_redirect(head.status) && job.req.max_redirects > 0) {
            std::string loc = head.get("Location");
            if (!loc.empty()) {
                if (redirects >= job.req.max_redirects)
                    return finish(Error(Errc::protocol_error, "too many redirects"));
                next = url->resolve(loc);
                if (!usable_url(next))
                    return finish(Error(Errc::protocol_error, "redirect to unsupported URL: " + loc.substr(0, 200)));
            }
        }

        // Body.
        const bool success = head.status >= 200 && head.status < 300;
        const bool stream = !next && success && job.req.on_body_chunk != nullptr;
        if (stream && job.req.on_stream_head) stream_head(jobp, head);
        size_t received = 0;
        size_t discard_cap = next ? kRedirectDrainMax : job.req.max_body;
        bool body_complete = false;
        auto sink = [&](ByteSpan d) -> Error {
            received += d.size();
            if (received > discard_cap) {
                if (next) return Error(Errc::too_large);  // stop draining; connection not reused
                return Error(Errc::too_large, "response body exceeds " + std::to_string(job.req.max_body) + " bytes");
            }
            if (next) return {};
            if (stream) return stream_chunk(jobp, d, dl);
            resp.body.append(reinterpret_cast<const char*>(d.data()), d.size());
            return {};
        };
        auto read_n = [&](u64 n) -> Error {
            while (n > 0) {
                if (reader->buffered() == 0) {
                    if (Error e = reader->fill()) {
                        if (e.code == Errc::eof) return Error(Errc::protocol_error, "connection closed before the response body was complete");
                        return e;
                    }
                }
                size_t take = static_cast<size_t>(std::min<u64>(n, reader->buffered()));
                if (Error e = sink(reader->peek().first(take))) return e;
                reader->consume(take);
                n -= take;
            }
            return {};
        };
        Error be;
        if (no_body) {
            body_complete = true;
        } else if (chunked) {
            std::string line;
            for (;;) {
                if ((be = reader->read_line(line, 4096))) break;
                std::string_view sz = trim(std::string_view(line).substr(0, line.find(';')));
                if (sz.empty() || sz.size() > 15) {
                    be = Error(Errc::protocol_error, "invalid chunk size");
                    break;
                }
                u64 n = 0;
                bool ok = true;
                for (char c : sz) {
                    int v = (c >= '0' && c <= '9') ? c - '0' : (c >= 'a' && c <= 'f') ? c - 'a' + 10 : (c >= 'A' && c <= 'F') ? c - 'A' + 10 : -1;
                    if (v < 0) {
                        ok = false;
                        break;
                    }
                    n = n * 16 + static_cast<u64>(v);
                }
                if (!ok) {
                    be = Error(Errc::protocol_error, "invalid chunk size");
                    break;
                }
                if (n == 0) {
                    size_t trailer_bytes = 0;
                    for (;;) {  // trailers
                        if ((be = reader->read_line(line, 8192))) break;
                        trailer_bytes += line.size();
                        if (line.empty()) break;
                        if (trailer_bytes > kMaxHeaderBytes) {
                            be = Error(Errc::protocol_error, "HTTP trailers too large");
                            break;
                        }
                    }
                    if (!be) body_complete = true;
                    break;
                }
                if (n > job.req.max_body && !next) {
                    be = Error(Errc::too_large, "response body exceeds " + std::to_string(job.req.max_body) + " bytes");
                    break;
                }
                if ((be = read_n(n))) break;
                if ((be = reader->read_line(line, 2))) break;
                if (!line.empty()) {
                    be = Error(Errc::protocol_error, "missing CRLF after chunk");
                    break;
                }
            }
            if (be.code == Errc::eof) be = Error(Errc::protocol_error, "connection closed in the middle of a chunked body");
        } else if (!until_close) {
            if (length > discard_cap) {
                be = next ? Error(Errc::too_large)
                          : Error(Errc::too_large, "response body exceeds " + std::to_string(job.req.max_body) + " bytes");
            } else {
                be = read_n(length);
                if (!be) body_complete = true;
            }
        } else {
            for (;;) {
                if (reader->buffered() > 0) {
                    size_t take = reader->buffered();
                    if ((be = sink(reader->peek().first(take)))) break;
                    reader->consume(take);
                }
                Error fe = reader->fill();
                if (fe.code == Errc::eof) {
                    body_complete = true;
                    break;
                }
                if (fe) {
                    be = fe;
                    break;
                }
            }
        }

        if (next) {
            // Redirect: the body was only drained; reuse the connection if clean.
            job.set_active(nullptr);
            if (!be && body_complete && keep_alive && reader->buffered() == 0) put_pooled(key, std::move(conn), kIdleTimeout);
            conn.reset();
            ++redirects;
            int s = head.status;
            if (s == 303 && method != "HEAD") {
                method = "GET";
                body.clear();
            } else if ((s == 301 || s == 302) && method == "POST") {
                method = "GET";
                body.clear();
            }
            const bool same_origin = next->scheme == url->scheme && next->host == url->host && next->port == url->port;
            std::erase_if(headers, [&](const auto& h) {
                if (!same_origin && (iequals(h.first, "Authorization") || iequals(h.first, "Cookie"))) return true;
                if (body.empty() && (iequals(h.first, "Content-Length") || iequals(h.first, "Content-Type"))) return true;
                if (iequals(h.first, "Host")) return !same_origin;
                return false;
            });
            url = std::move(next);
            continue;
        }

        if (be) return finish(be);
        job.set_active(nullptr);
        if (keep_alive && body_complete && reader->buffered() == 0 && !job.stopped()) {
            Duration idle_for = kIdleTimeout;
            std::string ka = to_lower(head.get("Keep-Alive"));
            if (auto p = ka.find("timeout="); p != std::string::npos) {
                std::string_view rest = std::string_view(ka).substr(p + 8);
                rest = rest.substr(0, rest.find(','));
                if (auto v = parse_uint(trim(rest)))
                    idle_for = std::min<Duration>(kIdleTimeout, std::chrono::seconds(*v > 1 ? *v - 1 : 0));
            }
            if (idle_for > Duration::zero()) put_pooled(key, std::move(conn), idle_for);
        }
        conn.reset();
        if (!success) {
            std::string what = "HTTP " + std::to_string(head.status);
            if (!head.reason.empty()) what += " " + head.reason.substr(0, 100);
            return finish(Error(Errc::http_error, std::move(what)));
        }
        return finish(Error{});
    }
}

}  // namespace mn::net
