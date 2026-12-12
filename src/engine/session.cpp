#include "engine/session.hpp"

#include <algorithm>
#include <chrono>
#include <climits>
#include <condition_variable>
#include <ctime>
#include <filesystem>
#include <format>

#include "base/encoding.hpp"
#include "base/fs.hpp"
#include "base/json.hpp"
#include "base/log.hpp"
#include "base/random.hpp"
#include "base/strings.hpp"
#include "crypto/sha1.hpp"
#include "crypto/sha_dispatch.hpp"
#include "dht/dht.hpp"
#include "engine/peer.hpp"
#include "engine/policy.hpp"
#include "engine/safety.hpp"
#include "engine/torrent.hpp"
#include "engine/transport.hpp"
#include "net/event_loop.hpp"
#include "net/http.hpp"
#include "net/interfaces.hpp"
#include "net/resolver.hpp"
#include "net/tcp.hpp"
#include "net/udp.hpp"
#include "storage/disk_io.hpp"
#include "utp/utp.hpp"
#include "tracker/lsd.hpp"
#include "tracker/portmap.hpp"
#include "tracker/tracker_manager.hpp"
#include "tracker/tracker_pool.hpp"
#include "tracker/udp_tracker.hpp"
#include "wire/extensions.hpp"

namespace mn::engine {

namespace {
constexpr int kMaxHalfOpen = 64;
const char* kDhtRouters[][2] = {{"router.bittorrent.com", "6881"},
                                {"dht.transmissionbt.com", "6881"},
                                {"router.utorrent.com", "6881"},
                                {"dht.libtorrent.org", "25401"}};

i64 unix_now() { return static_cast<i64>(std::time(nullptr)); }

FailReason fail_reason(const Error& e) {
    switch (e.code) {
        case Errc::timed_out: return FailReason::timeout;
        case Errc::connection_refused: return FailReason::refused;
        case Errc::connection_reset:
        case Errc::connection_aborted: return FailReason::reset;
        default: return FailReason::other;
    }
}
}  // namespace

// ---------------------------------------------------------------------------
// Impl: network objects and adapters for the sans-IO modules.
// ---------------------------------------------------------------------------
struct Session::Impl final : public tracker::TrackerIo, public tracker::PortMapIo {
    Session& s;
    explicit Impl(Session& session) : s(session) {}

    std::unique_ptr<net::TcpListener> listen4, listen6;
    std::unique_ptr<net::UdpSocket> udp4, udp6, lsd_sock, ssdp_sock;
    std::unique_ptr<net::HttpClient> http;
    std::unique_ptr<net::HttpClient> web_http;  // web seeds: own workers, so downloads never delay announces
    std::unique_ptr<net::Resolver> resolver;
    std::unique_ptr<dht::Node> dht4, dht6;
    std::unique_ptr<tracker::UdpTrackerClient> udp_tracker;
    std::unique_ptr<tracker::Lsd> lsd;
    std::unique_ptr<tracker::PortMapper> portmap;
    std::unique_ptr<utp::Context> utp4, utp6;  // share the main UDP sockets
    std::optional<IpAddress> gateway;
    u64 tick_timer = 0, fast_timer = 0;

    // --- TrackerIo ---
    u64 http_get(const std::string& url, Millis timeout, tracker::TrackerIo::HttpCallback cb) override {
        net::HttpRequest req;
        req.url = url;
        req.timeout = timeout;
        req.user_agent = s.settings_.anonymous_mode ? std::string() : std::string("Monsoon/0.1.0");
        return http->request(std::move(req), [cb](net::HttpResponse r) {
            Error e = r.error;
            if (e == Errc::http_error) e = {};  // status is reported separately
            cb(e, r.status, std::move(r.body));
        });
    }
    void cancel_http(u64 id) override { http->cancel(id); }
    u64 resolve(const std::string& host, u16 port, tracker::TrackerIo::ResolveCallback cb) override {
        return resolver->resolve(host, port, [cb](Error e, std::vector<Endpoint> eps) { cb(e, std::move(eps)); });
    }
    void cancel_resolve(u64 id) override { resolver->cancel(id); }
    tracker::UdpTrackerClient& udp() override { return *udp_tracker; }
    bool udp_ipv4() const override { return udp4 != nullptr; }
    bool udp_ipv6() const override { return udp6 != nullptr; }
    TimePoint now() const override { return s.now(); }

    // --- PortMapIo ---
    Network network() override {
        Network n;
        if (auto gw = net::default_gateway(IpAddress::Family::v4)) {
            n.gateway = gw->address;
            for (const auto& itf : net::list_interfaces()) {
                if (itf.index != gw->interface_index) continue;
                for (const auto& a : itf.addresses)
                    if (a.addr.is_v4()) {
                        n.local = a.addr;
                        break;
                    }
            }
        }
        gateway = n.gateway;
        return n;
    }
    void send_natpmp(const Endpoint& to, ByteSpan data) override {
        if (udp4) udp4->send_to(to, data);
    }
    void send_ssdp(const Endpoint& to, ByteSpan data) override {
        if (ssdp_sock) ssdp_sock->send_to(to, data);
    }
    u64 http_request(const tracker::PortMapIo::HttpRequest& r, tracker::PortMapIo::HttpCallback cb) override {
        net::HttpRequest req;
        req.method = r.method;
        req.url = r.url;
        req.headers = r.headers;
        req.body = r.body;
        req.timeout = r.timeout;
        req.max_redirects = 0;
        req.max_body = 256 * 1024;
        return http->request(std::move(req), [cb](net::HttpResponse resp) {
            Error e = resp.error;
            if (e == Errc::http_error) e = {};
            cb(e, resp.status, std::move(resp.body));
        });
    }
};

// ---------------------------------------------------------------------------
// Construction
// ---------------------------------------------------------------------------
std::unique_ptr<Session> Session::create(SessionOptions opts, Error& err) {
    if (Error e = fs::create_directories(fs::join(opts.state_dir, "torrents"))) {
        err = e;
        return nullptr;
    }
    std::unique_ptr<Session> s(new Session(std::move(opts)));
    s->start();
    return s;
}

Session::Session(SessionOptions opts) : opts_(std::move(opts)) {
    alive_ = std::make_shared<bool>(true);
    impl_ = std::make_unique<Impl>(*this);
    // Settings
    if (auto data = fs::read_file(fs::join(opts_.state_dir, "settings.json"))) {
        if (auto j = Json::parse(as_string_view(*data))) settings_ = settings_from_json(*j);
    }
    if (settings_.download_dir.empty()) settings_.download_dir = opts_.default_download_dir;
    settings_copy_ = settings_;
    peer_id_ = wire::generate_peer_id();
    global_down_ = down_lim_.create(0);
    global_up_ = up_lim_.create(0);
}

Session::~Session() {
    if (loop_) {
        MN_INFO("session", "shutting down");
        // Save everything and stop trackers politely before shutting down.
        std::mutex m;
        std::condition_variable cv;
        bool done = false;
        loop_->post([&] {
            shutting_down_ = true;
            for (auto& [id, t] : torrents_) save_resume(*t);
            save_session_state();
            for (auto& [id, t] : torrents_) t->set_active(false);
            if (impl_->portmap) impl_->portmap->stop(now());
            std::lock_guard lk(m);
            done = true;
            cv.notify_all();
        });
        {
            std::unique_lock lk(m);
            cv.wait_for(lk, std::chrono::seconds(5), [&] { return done; });
        }
        // Give "stopped" announces a moment, then tear down on the loop thread.
        loop_->post([this] {
            loop_->add_timer(std::chrono::milliseconds(1500), [this] {
                *alive_ = false;
                for (auto& [cid, w] : connecting_)
                    if (auto s = w.lock(); s && *s) (*s)->close();  // aborts the connect, freeing its callback
                connecting_.clear();
                for (auto& [cid, s] : utp_connecting_) s->reset();
                utp_connecting_.clear();
                pending_.clear();
                torrents_.clear();
                if (impl_->utp4) impl_->utp4->flush(now());  // FINs from the peers just closed
                if (impl_->utp6) impl_->utp6->flush(now());
                impl_->utp4.reset();
                impl_->utp6.reset();
                impl_->dht4.reset();
                impl_->dht6.reset();
                impl_->lsd.reset();
                impl_->portmap.reset();
                impl_->udp_tracker.reset();
                impl_->listen4.reset();
                impl_->listen6.reset();
                impl_->udp4.reset();
                impl_->udp6.reset();
                impl_->lsd_sock.reset();
                impl_->ssdp_sock.reset();
                rss_.reset();
                impl_->http.reset();
                impl_->web_http.reset();
                impl_->resolver.reset();
                loop_->stop();
            });
        });
        if (thread_.joinable()) thread_.join();
        disk_.reset();
        loop_.reset();
        MN_INFO("session", "stopped");
    }
}

void Session::start() {
    loop_ = std::make_unique<net::EventLoop>();
    storage::DiskIoConfig dc;
    disk_ = std::make_unique<storage::DiskIo>(dc, [this](std::function<void()> fn) { loop_->post(std::move(fn)); });
    pool_ = std::make_unique<tracker::TrackerPool>(true, unix_now());
    // Initialisation is queued before the thread starts, so it always runs
    // before any command the UI posts (FIFO).
    loop_->post([this] {
            started_ = now();
            last_wall_ = unix_now();
            impl_->http = std::make_unique<net::HttpClient>(*loop_, 8);
            impl_->web_http = std::make_unique<net::HttpClient>(*loop_, 16);
            impl_->resolver = std::make_unique<net::Resolver>(*loop_, 2);
            load_state();
            apply_http_proxy();
            start_rss();
            open_network();
            queue_dirty_ = true;
            manage_queue();
            publish_snapshot();
            impl_->tick_timer = loop_->add_timer(std::chrono::seconds(1), [this] { tick(); });
            impl_->fast_timer = loop_->add_timer(std::chrono::milliseconds(50), [this] { fast_tick(); });
            if (settings_.fetch_tracker_lists) fetch_tracker_list();
    });
    thread_ = std::thread([this] { loop_->run(); });
}

TimePoint Session::now() const { return loop_ ? loop_->now() : Clock::now(); }

void Session::run_on_loop(std::function<void()> fn) {
    if (!loop_) return;
    loop_->post([this, fn = std::move(fn)] {
        fn();
        request_publish();
    });
}

// ---------------------------------------------------------------------------
// Network setup
// ---------------------------------------------------------------------------
void Session::open_network() {
    close_network();
    if (vpn_down_) return;
    if (listen_port_ == 0) listen_port_ = settings_.listen_port;
    if (listen_port_ == 0) listen_port_ = static_cast<u16>(random_range(20000, 60999));
    std::optional<IpAddress> bind4, bind6;
    if (!settings_.bind_interface.empty()) {
        for (const auto& itf : net::list_interfaces()) {
            if (itf.name != settings_.bind_interface && itf.friendly_name != settings_.bind_interface) continue;
            for (const auto& a : itf.addresses) {
                if (a.addr.is_v4() && !bind4) bind4 = a.addr;
                if (a.addr.is_v6() && !bind6 && !a.addr.is_link_local()) bind6 = a.addr;
            }
        }
    }
    // Try the configured port, then a few random ones if it's taken.
    for (int attempt = 0; attempt < 5; ++attempt) {
        auto l4 = std::make_unique<net::TcpListener>(*loop_);
        Error e = l4->listen(Endpoint(bind4.value_or(IpAddress::any_v4()), listen_port_));
        auto u4 = std::make_unique<net::UdpSocket>(*loop_);
        Error eu = e ? e : u4->bind(Endpoint(bind4.value_or(IpAddress::any_v4()), listen_port_));
        if (!e && !eu) {
            impl_->listen4 = std::move(l4);
            impl_->udp4 = std::move(u4);
            listen_ok_ = true;
            listen_error_.clear();
            break;
        }
        listen_error_ = (e ? e : eu).message();
        listen_ok_ = false;
        if (settings_.listen_port != 0 && attempt == 0) MN_WARN("session", "port {} unavailable: {}", listen_port_, listen_error_);
        listen_port_ = static_cast<u16>(random_range(20000, 60999));
    }
    if (impl_->udp4) {
        impl_->udp4->set_buffer_sizes(4 << 20, 4 << 20);
        impl_->udp4->set_receive_handler([this](const Endpoint& from, ByteSpan d) { on_udp(from, d, false); });
    }
    {
        auto l6 = std::make_unique<net::TcpListener>(*loop_);
        if (!l6->listen(Endpoint(bind6.value_or(IpAddress::any_v6()), listen_port_))) impl_->listen6 = std::move(l6);
        auto u6 = std::make_unique<net::UdpSocket>(*loop_);
        if (!u6->bind(Endpoint(bind6.value_or(IpAddress::any_v6()), listen_port_))) {
            u6->set_buffer_sizes(2 << 20, 2 << 20);
            u6->set_receive_handler([this](const Endpoint& from, ByteSpan d) { on_udp(from, d, true); });
            impl_->udp6 = std::move(u6);
        }
    }
    if (impl_->listen4) accept_next(impl_->listen4.get());
    if (impl_->listen6) accept_next(impl_->listen6.get());
    MN_INFO("session", "listening on port {} (tcp {}{}, udp {}{})", listen_port_, impl_->listen4 ? "v4" : "", impl_->listen6 ? "+v6" : "",
            impl_->udp4 ? "v4" : "", impl_->udp6 ? "+v6" : "");

    // uTP shares the main sockets too.
    {
        utp::Config uc;
        uc.max_streams = 1024;
        if (impl_->udp4) {
            impl_->utp4 = std::make_unique<utp::Context>([this](const Endpoint& to, ByteSpan p) {
                if (impl_->udp4) impl_->udp4->send_to(to, p);
            }, uc);
            impl_->utp4->set_accept_handler([this](std::shared_ptr<utp::Stream> s) { on_utp_accept(std::move(s)); });
            impl_->utp4->set_accepting(settings_.enable_utp);
        }
        if (impl_->udp6) {
            uc.min_packet_size = 1232 - 8;  // IPv6 minimum MTU minus headers
            impl_->utp6 = std::make_unique<utp::Context>([this](const Endpoint& to, ByteSpan p) {
                if (impl_->udp6) impl_->udp6->send_to(to, p);
            }, uc);
            impl_->utp6->set_accept_handler([this](std::shared_ptr<utp::Stream> s) { on_utp_accept(std::move(s)); });
            impl_->utp6->set_accepting(settings_.enable_utp);
        }
    }

    // UDP trackers share the main sockets.
    impl_->udp_tracker = std::make_unique<tracker::UdpTrackerClient>([this](const Endpoint& to, ByteSpan p) {
        if (to.is_v4() && impl_->udp4) impl_->udp4->send_to(to, p);
        else if (to.is_v6() && impl_->udp6) impl_->udp6->send_to(to, p);
    });

    // DHT
    if (settings_.enable_dht) {
        dht::Config c4;
        c4.family = IpAddress::Family::v4;
        Hash20 id4{};
        impl_->dht4 = std::make_unique<dht::Node>(c4, [this](const Endpoint& to, ByteSpan p) {
            if (impl_->udp4) impl_->udp4->send_to(to, p);
        }, id4);
        impl_->dht4->set_external_ip_callback([this](const IpAddress& ip) { vote_external_ip(ip, "dht"); });
        if (impl_->udp6) {
            dht::Config c6;
            c6.family = IpAddress::Family::v6;
            impl_->dht6 = std::make_unique<dht::Node>(c6, [this](const Endpoint& to, ByteSpan p) {
                if (impl_->udp6) impl_->udp6->send_to(to, p);
            }, Hash20{});
            impl_->dht6->set_other_family(impl_->dht4.get());
            impl_->dht4->set_other_family(impl_->dht6.get());
        }
        if (auto st = fs::read_file(fs::join(opts_.state_dir, "dht.dat"))) impl_->dht4->load_state(ByteSpan(*st), now());
        if (auto st = fs::read_file(fs::join(opts_.state_dir, "dht6.dat")); st && impl_->dht6) impl_->dht6->load_state(ByteSpan(*st), now());
        for (auto& r : kDhtRouters) {
            impl_->resolver->resolve(r[0], static_cast<u16>(std::atoi(r[1])), [this](Error e, std::vector<Endpoint> eps) {
                if (e) return;
                std::vector<Endpoint> v4, v6;
                for (const auto& ep : eps) (ep.is_v4() ? v4 : v6).push_back(ep);
                if (impl_->dht4 && !v4.empty()) impl_->dht4->bootstrap(v4, now());
                if (impl_->dht6 && !v6.empty()) impl_->dht6->bootstrap(v6, now());
            });
        }
    }

    // LSD
    if (settings_.enable_lsd) {
        auto ls = std::make_unique<net::UdpSocket>(*loop_);
        net::UdpSocket::BindOptions bo;
        bo.reuse_address = true;
        if (!ls->bind(Endpoint(IpAddress::any_v4(), 6771), bo) && !ls->join_multicast(tracker::Lsd::multicast_v4().addr)) {
            ls->set_multicast_ttl(1);
            ls->set_receive_handler([this](const Endpoint& from, ByteSpan d) {
                if (impl_->lsd) impl_->lsd->on_packet(from, d, now());
            });
            impl_->lsd_sock = std::move(ls);
            impl_->lsd = std::make_unique<tracker::Lsd>(
                [this](const Endpoint& to, ByteSpan d) {
                    if (impl_->lsd_sock) impl_->lsd_sock->send_to(to, d);
                },
                [this](const Hash20& ih, const Endpoint& peer) {
                    for (auto& [id, t] : torrents_)
                        if (t->matches_handshake(ih)) t->add_peers({peer}, PeerSource::lsd);
                },
                listen_port_);
            for (auto& [id, t] : torrents_)
                if (t->active() && !t->is_private()) impl_->lsd->add_torrent(t->handshake_hash(), now());
        }
    }

    // Port mapping (UPnP / NAT-PMP / PCP)
    if (settings_.port_mapping) {
        auto ss = std::make_unique<net::UdpSocket>(*loop_);
        if (!ss->bind(Endpoint(IpAddress::any_v4(), 0))) {
            ss->set_receive_handler([this](const Endpoint& from, ByteSpan d) {
                if (impl_->portmap) impl_->portmap->on_ssdp_packet(from, d, now());
            });
            impl_->ssdp_sock = std::move(ss);
        }
        impl_->portmap = std::make_unique<tracker::PortMapper>(*impl_);
        impl_->portmap->on_external_ip = [this](const IpAddress& ip) { vote_external_ip(ip, "router"); };
        impl_->portmap->on_status_changed = [this] { request_publish(); };
        impl_->portmap->set_ports(listen_port_, listen_port_, now());
        impl_->portmap->start(now());
    }
    net_fingerprint_ = net::network_fingerprint();
}

void Session::close_network() {
    if (impl_->portmap) impl_->portmap->stop(now());
    impl_->listen4.reset();
    impl_->listen6.reset();
    if (impl_->dht4) fs::write_file_atomic(fs::join(opts_.state_dir, "dht.dat"), ByteSpan(impl_->dht4->save_state()));
    if (impl_->dht6) fs::write_file_atomic(fs::join(opts_.state_dir, "dht6.dat"), ByteSpan(impl_->dht6->save_state()));
    impl_->dht4.reset();
    impl_->dht6.reset();
    impl_->lsd.reset();
    impl_->lsd_sock.reset();
    impl_->udp_tracker.reset();
    // uTP streams die with their context: end those peers first.
    for (auto& [id, t] : torrents_) t->drop_utp_peers();
    pending_.erase(std::remove_if(pending_.begin(), pending_.end(), [](const auto& p) { return p->is_utp(); }), pending_.end());
    for (auto& [cid, s] : utp_connecting_) s->reset();
    half_open_ -= static_cast<int>(utp_connecting_.size());
    utp_connecting_.clear();
    impl_->utp4.reset();
    impl_->utp6.reset();
    impl_->udp4.reset();
    impl_->udp6.reset();
    impl_->ssdp_sock.reset();
    listen_ok_ = false;
}

void Session::on_udp(const Endpoint& from, ByteSpan data, bool v6) {
    if (data.empty()) return;
    TimePoint t = now();
    if (impl_->udp_tracker && impl_->udp_tracker->on_packet(from, data, t)) return;
    if (data[0] == 'd') {
        Endpoint src = from;
        if (v6 && from.addr.is_v4_mapped()) src = Endpoint(from.addr.unmapped(), from.port);
        dht::Node* node = src.is_v4() ? impl_->dht4.get() : impl_->dht6.get();
        if (node && node->on_packet(src, data, t)) return;
    }
    if (!v6 && impl_->portmap && from.port == 5351 && impl_->gateway && from.addr == *impl_->gateway &&
        impl_->portmap->on_natpmp_packet(from, data, t))
        return;
    if (utp::Context::looks_like_utp(data)) {
        Endpoint src = v6 && from.addr.is_v4_mapped() ? Endpoint(from.addr.unmapped(), from.port) : from;
        utp::Context* ctx = v6 ? impl_->utp6.get() : impl_->utp4.get();
        if (ctx && ctx->on_packet(src, data, t)) request_utp_flush();
    }
}

void Session::request_utp_flush() {
    if (utp_flush_pending_) return;
    utp_flush_pending_ = true;
    // Runs after the current batch of datagrams, so acks and data coalesce.
    loop_->post([this, alive = alive_] {
        if (!*alive) return;
        utp_flush_pending_ = false;
        TimePoint t = now();
        if (impl_->utp4) impl_->utp4->flush(t);
        if (impl_->utp6) impl_->utp6->flush(t);
    });
}

UtpHooks Session::utp_hooks() {
    UtpHooks h;
    auto alive = alive_;
    h.request_flush = [this, alive] {
        if (*alive) request_utp_flush();
    };
    h.post = [this, alive](std::function<void()> fn) {
        if (*alive) loop_->post(std::move(fn));
    };
    return h;
}

void Session::on_utp_accept(std::shared_ptr<utp::Stream> s) {
    Endpoint ep = s->remote();
    if (!settings_.enable_utp || ip_blocked(ep.addr) || pending_.size() >= 200 || vpn_down_) {
        s->reset();
        return;
    }
    Peer::Options o;
    o.outgoing = false;
    o.source = PeerSource::incoming;
    auto p = std::make_unique<Peer>(*this, nullptr, make_utp_transport(std::move(s), ep, utp_hooks()), ep, o);
    Peer* raw = p.get();
    pending_.push_back(std::move(p));
    raw->start();
}

void Session::accept_next(net::TcpListener* l) {
    l->accept([this, l](Error e, std::unique_ptr<net::TcpSocket> sock) {
        if (!*alive_) return;
        if (e) {
            if (e != Errc::aborted && (l == impl_->listen4.get() || l == impl_->listen6.get())) accept_next(l);
            return;
        }
        auto rem = sock->remote_endpoint();
        if (rem && !ip_blocked(rem->addr) && pending_.size() < 200) {
            Endpoint ep(rem->addr.unmapped(), rem->port);
            Peer::Options o;
            o.outgoing = false;
            o.source = PeerSource::incoming;
            auto p = std::make_unique<Peer>(*this, nullptr, make_tcp_transport(std::move(sock), ep), ep, o);
            Peer* raw = p.get();
            pending_.push_back(std::move(p));
            raw->start();
        }
        accept_next(l);
    });
}

// ---------------------------------------------------------------------------
// Peers
// ---------------------------------------------------------------------------
std::optional<Hash20> Session::find_hash_by_req2(const Hash20& req2) {
    for (auto& [id, t] : torrents_) {
        Hash20 h = t->handshake_hash();
        if (crypto::sha1({as_bytes("req2"), h.span()}) == req2) return h;
        // Hybrid torrents: peers that know we speak v2 (an upgraded
        // connection before) encrypt with the v2 hash.
        if (t->info_hashes().has_v1() && t->info_hashes().has_v2()) {
            Hash20 v2 = t->info_hashes().v2_truncated();
            if (crypto::sha1({as_bytes("req2"), v2.span()}) == req2) return v2;
        }
    }
    return std::nullopt;
}

Torrent* Session::attach_incoming(Peer* p, const Hash20& ih) {
    for (auto& [id, t] : torrents_) {
        if (!t->matches_handshake(ih) || !t->active() || t->user_paused() || t->errored()) continue;
        for (auto it = pending_.begin(); it != pending_.end(); ++it) {
            if (it->get() != p) continue;
            std::unique_ptr<Peer> owned = std::move(*it);
            pending_.erase(it);
            t->adopt(std::move(owned));
            return t.get();
        }
    }
    return nullptr;
}

void Session::on_pending_closed(Peer* p) {
    loop_->post([this, p, alive = alive_] {
        if (!*alive) return;
        pending_.erase(std::remove_if(pending_.begin(), pending_.end(), [p](const auto& u) { return u.get() == p; }), pending_.end());
    });
}

void Session::post_sweep(Torrent* t) {
    TorrentId id = t->id();
    loop_->post([this, id, alive = alive_] {
        if (!*alive) return;
        (void)find(id);  // torrents sweep closed peers in tick; nothing else to do
    });
}

void Session::on_incoming_peer(const Endpoint& ep) {
    if (ep.addr.is_global()) last_incoming_ = now();
}

bool Session::connections_full() const {
    size_t total = pending_.size();
    for (const auto& [id, t] : torrents_) total += t->num_peers();
    return static_cast<int>(total) >= settings_.max_connections;
}

bool Session::can_connect() const { return !vpn_down_ && half_open_ < kMaxHalfOpen && !connections_full(); }

std::optional<net::ProxyConfig> Session::proxy_config() const {
    const ProxySettings& ps = settings_.proxy;
    if (ps.type == ProxyType::none || ps.host.empty() || ps.port == 0) return std::nullopt;
    net::ProxyConfig c;
    c.type = ps.type == ProxyType::socks5 ? net::ProxyConfig::Type::socks5 : net::ProxyConfig::Type::http_connect;
    c.host = ps.host;
    c.port = ps.port;
    c.user = ps.user;
    c.password = ps.password;
    c.proxy_peer_connections = ps.peers;
    c.proxy_hostname_lookups = true;
    return c;
}

bool Session::proxy_peers() const { return settings_.proxy.peers && proxy_config().has_value(); }

void Session::apply_http_proxy() {
    auto c = proxy_config();
    std::optional<net::ProxyConfig> use = c && settings_.proxy.trackers ? c : std::nullopt;
    if (impl_->http) impl_->http->set_proxy(use);
    if (impl_->web_http) impl_->web_http->set_proxy(use);  // web seeds
}

void Session::start_rss() {
    RssManager::Hooks h;
    h.fetch = [this](const std::string& url, std::function<void(Error, std::string)> done) {
        net::HttpRequest hr;
        hr.url = url;
        hr.timeout = std::chrono::seconds(30);
        hr.max_body = 8u << 20;
        hr.user_agent = http_user_agent();
        impl_->http->request(std::move(hr), [done = std::move(done), alive = alive_](net::HttpResponse r) {
            if (!*alive) return;
            if (r.error) done(r.error, {});
            else if (r.status != 200) done(Error(Errc::http_error, std::format("the server answered HTTP {}", r.status)), {});
            else done({}, std::move(r.body));
        });
    };
    h.add = [this](const RssRule* rule, const FeedItem& item, std::function<void(Error)> failed_later) -> Error {
        AddRequest req;
        req.source = item.link;
        if (req.source.empty() || (!looks_like_magnet(req.source) && !istarts_with(req.source, "http")))
            req.source = item.info_hash.size() == 40 ? "magnet:?xt=urn:btih:" + item.info_hash : std::string();
        if (req.source.empty()) return Error(Errc::invalid_argument, "the item has no torrent link");
        if (rule) {
            req.save_path = rule->save_path;
            req.category = rule->category;
            req.paused = rule->add_paused;
        }
        req.unattended = rule != nullptr;
        req.on_fetched = [failed_later = std::move(failed_later)](Error e) {
            if (e && failed_later) failed_later(std::move(e));
        };
        Error e = add(req);
        if (e && e.message().find("already in your list") != std::string::npos) return {};
        return e;
    };
    h.notice = [this](Severity s, std::string text) { notice(s, std::move(text)); };
    rss_ = std::make_unique<RssManager>(fs::join(opts_.state_dir, "rss.json"), std::move(h));
    rss_->load();
}

bool Session::connect_peer(Torrent& t, const Endpoint& ep, PeerSource source, bool utp_hint, bool encrypt) {
    (void)utp_hint;  // like libtorrent, assume uTP until a peer proves otherwise
    if (!can_connect() || ip_blocked(ep.addr)) return false;
    if (ep.is_v6() && !impl_->listen6 && !impl_->udp6) return false;
    utp::Context* ctx = ep.is_v4() ? impl_->utp4.get() : impl_->utp6.get();
    // UDP is bound to the chosen interface too. A proxy only carries TCP, so
    // proxied peers never use uTP (it would bypass the proxy).
    bool proxied = proxy_peers();
    bool use_utp = ctx && settings_.enable_utp && !proxied && !no_utp_.contains(ep);
    if (!use_utp && !settings_.enable_tcp && !proxied) return false;
    ++half_open_;
    if (use_utp) connect_utp(t.id(), ep, source, encrypt);
    else connect_tcp(t.id(), ep, source, encrypt);
    return true;
}

// uTP first; on failure the same attempt continues over TCP (half_open_ stays
// counted until the attempt as a whole ends).
void Session::connect_utp(const TorrentId& tid, const Endpoint& ep, PeerSource source, bool encrypt) {
    utp::Context* ctx = ep.is_v4() ? impl_->utp4.get() : impl_->utp6.get();
    u64 cid = ++next_connect_;
    auto fallback = [this, tid, ep, source, encrypt](Error e) {
        if (no_utp_.size() > 20000) no_utp_.clear();
        no_utp_.insert(ep);
        Torrent* tt = find(tid);
        if (settings_.enable_tcp && tt && tt->active() && !vpn_down_) {
            connect_tcp(tid, ep, source, encrypt);
            return;
        }
        --half_open_;
        if (tt) tt->on_connect_failed(ep, fail_reason(e));
    };
    auto stream = ctx->connect(ep, now(), [this, cid, tid, ep, source, encrypt, fallback, alive = alive_](Error e) {
        if (!*alive) return;
        auto it = utp_connecting_.find(cid);
        if (it == utp_connecting_.end()) return;  // aborted
        std::shared_ptr<utp::Stream> s = std::move(it->second);
        utp_connecting_.erase(it);
        if (e) {
            fallback(e);
            return;
        }
        --half_open_;
        Torrent* tt = find(tid);
        if (!tt || !tt->active()) {
            s->reset();
            return;
        }
        Peer::Options o;
        o.outgoing = true;
        o.encrypt = encrypt;
        o.source = source;
        auto p = std::make_unique<Peer>(*this, tt, make_utp_transport(std::move(s), ep, utp_hooks()), ep, o);
        Peer* pr = tt->adopt(std::move(p));
        pr->start();
        request_utp_flush();
    });
    if (!stream) {  // stream limit reached
        loop_->post([fallback, alive = alive_] {
            if (*alive) fallback(Error(Errc::other, "uTP stream limit"));
        });
        return;
    }
    utp_connecting_[cid] = std::move(stream);
}

void Session::connect_tcp(const TorrentId& tid, const Endpoint& ep, PeerSource source, bool encrypt) {
    auto sock = std::make_unique<net::TcpSocket>(*loop_);
    net::TcpSocket* raw = sock.get();
    net::ConnectOptions co;
    if (!settings_.bind_interface.empty()) co.bind_interface = settings_.bind_interface;
    if (proxy_peers()) co.proxy = proxy_config();
    auto shared = std::make_shared<std::unique_ptr<net::TcpSocket>>(std::move(sock));
    auto done = std::make_shared<bool>(false);
    u64 cid = ++next_connect_;
    connecting_[cid] = shared;
    u64 timer = loop_->add_timer(std::chrono::seconds(10), [this, shared, done, tid, ep, cid, alive = alive_] {
        if (!*alive || *done) return;
        *done = true;
        --half_open_;
        connecting_.erase(cid);
        (*shared)->close();
        if (Torrent* tt = find(tid)) tt->on_connect_failed(ep, FailReason::timeout);
        loop_->post([shared] {});  // release the socket after its callback fires
    });
    bool proxied = co.proxy.has_value();
    raw->connect(ep, [this, shared, done, timer, tid, ep, source, encrypt, cid, proxied, alive = alive_](Error e) {
        if (!*alive || *done) return;
        *done = true;
        --half_open_;
        connecting_.erase(cid);
        loop_->cancel_timer(timer);
        if (proxied) {  // tell "the proxy is broken" apart from "this peer is gone"
            if (!e) proxy_fail_streak_ = 0;
            else if (e.code == Errc::proxy_error) {
                ++proxy_fail_streak_;
                proxy_last_error_ = e.message();
            }
        }
        Torrent* tt = find(tid);
        if (e) {
            if (tt) tt->on_connect_failed(ep, fail_reason(e));
            loop_->post([shared] {});
            return;
        }
        if (!tt || !tt->active()) {
            loop_->post([shared] {});
            return;
        }
        Peer::Options o;
        o.outgoing = true;
        o.encrypt = encrypt;
        o.source = source;
        auto p = std::make_unique<Peer>(*this, tt, make_tcp_transport(std::move(*shared), ep), ep, o);
        Peer* pr = tt->adopt(std::move(p));
        pr->start();
    }, co);
}

void Session::add_dht_node(const Endpoint& ep) {
    if (ep.is_v4() && impl_->dht4) impl_->dht4->add_node(ep, now());
    else if (ep.is_v6() && impl_->dht6) impl_->dht6->add_node(ep, now());
}

void Session::dht_get_peers(Torrent& t, const Hash20& hash, bool seed) {
    TorrentId tid = t.id();
    dht::AnnounceOptions ao;
    ao.announce = true;
    ao.port = listen_port_;
    ao.seed = seed;
    for (dht::Node* n : {impl_->dht4.get(), impl_->dht6.get()}) {
        if (!n) continue;
        n->get_peers(
            hash, now(),
            [this, tid](const std::vector<Endpoint>& peers) {
                if (Torrent* tt = find(tid)) tt->add_peers(peers, PeerSource::dht);
            },
            [](const dht::LookupResult&) {}, ao);
    }
}

void Session::lsd_add(const Hash20& h) {
    if (impl_->lsd) impl_->lsd->add_torrent(h, now());
}
void Session::lsd_remove(const Hash20& h) {
    if (impl_->lsd) impl_->lsd->remove_torrent(h);
}
void Session::lsd_announce(const Hash20& h) {
    if (impl_->lsd) impl_->lsd->announce_now(h, now());
}

tracker::TrackerIo& Session::tracker_io() { return *impl_; }

net::HttpClient* Session::web_seed_http() { return impl_ ? impl_->web_http.get() : nullptr; }

bool Session::dht_enabled() const { return impl_->dht4 != nullptr; }

int Session::dht_nodes() const {
    int n = 0;
    if (impl_->dht4) n += static_cast<int>(impl_->dht4->stats().nodes_good);
    if (impl_->dht6) n += static_cast<int>(impl_->dht6->stats().nodes_good);
    return n;
}

bool Session::disk_throttled() const { return disk_ && disk_->should_throttle_downloads(); }

i64 Session::effective_down_limit() const { return settings_.alt_speed ? settings_.alt_down_limit : settings_.down_limit; }
i64 Session::effective_up_limit() const { return settings_.alt_speed ? settings_.alt_up_limit : settings_.up_limit; }

std::optional<IpAddress> Session::external_ip() const { return external_ip_; }

void Session::vote_external_ip(const IpAddress& ip, std::string_view source) {
    (void)source;
    IpAddress a = ip.unmapped();
    if (!a.is_global()) return;
    int& v = ip_votes_[a];
    ++v;
    auto best = std::max_element(ip_votes_.begin(), ip_votes_.end(), [](auto& x, auto& y) { return x.second < y.second; });
    if (best != ip_votes_.end() && (!external_ip_ || *external_ip_ != best->first) && best->second >= 2) {
        external_ip_ = best->first;
        MN_INFO("session", "external IP is {}", external_ip_->to_string());
        if (external_ip_->is_v4() && impl_->dht4) impl_->dht4->set_external_ip(*external_ip_, now());
        if (external_ip_->is_v6() && impl_->dht6) impl_->dht6->set_external_ip(*external_ip_, now());
        for (auto& [id, t] : torrents_) t->on_network_changed();
    }
}

bool Session::ip_blocked(const IpAddress& ip) const { return settings_.ip_filter && ip_filter_.blocked(ip); }

// ---------------------------------------------------------------------------
// Ticks
// ---------------------------------------------------------------------------
void Session::fast_tick() {
    TimePoint t = now();
    Duration dt = last_fast_ == TimePoint{} ? std::chrono::milliseconds(50) : t - last_fast_;
    last_fast_ = t;
    down_lim_.tick(dt);
    up_lim_.tick(dt);
    if (impl_->utp4) impl_->utp4->tick(t);
    if (impl_->utp6) impl_->utp6->tick(t);
    impl_->fast_timer = loop_->add_timer(std::chrono::milliseconds(50), [this] { fast_tick(); });
}

void Session::tick() {
    TimePoint t = now();
    ++tick_count_;
    down_.tick();
    up_.tick();
    session_down_ = down_.total();
    session_up_ = up_.total();
    down_hist_.push(static_cast<float>(down_.smooth()));
    up_hist_.push(static_cast<float>(up_.smooth()));
    if (impl_->dht4) impl_->dht4->tick(t);
    if (impl_->dht6) impl_->dht6->tick(t);
    if (impl_->udp_tracker) impl_->udp_tracker->tick(t);
    if (impl_->lsd) impl_->lsd->tick(t);
    if (impl_->portmap) impl_->portmap->tick(t);
    downloading_peers_ = 0;
    for (auto& [id, tor] : torrents_) {
        tor->tick(t);
        downloading_peers_ += tor->downloading_peers();
    }
    // Incoming connections that never completed a handshake.
    pending_.erase(std::remove_if(pending_.begin(), pending_.end(), [&](auto& p) {
                       p->tick(t);
                       return p->closed();
                   }),
                   pending_.end());
    manage_queue();
    if (tick_count_ % 5 == 0) check_network();
    if (tick_count_ % 30 == 0) check_schedule();
    if (tick_count_ % 10 == 0) scan_watch_folder();
    if (rss_ && tick_count_ % 5 == 0) rss_->tick(unix_now());
    if (tick_count_ % 300 == 0) {
        for (auto& [id, tor] : torrents_)
            if (tor->dirty()) save_resume(*tor);
        save_session_state();
    }
    if (tick_count_ % 86400 == 0 && settings_.fetch_tracker_lists) fetch_tracker_list();
    // Wake from sleep: the wall clock jumped far beyond the tick.
    i64 wall = unix_now();
    if (last_wall_ && wall - last_wall_ > 30 && settings_.auto_retry) {
        MN_INFO("session", "resumed after {}s (sleep?), reconnecting", wall - last_wall_);
        for (auto& [id, tor] : torrents_) tor->on_network_changed();
        if (impl_->portmap) impl_->portmap->network_changed(t);
    }
    last_wall_ = wall;
    publish_snapshot();
    impl_->tick_timer = loop_->add_timer(std::chrono::seconds(1), [this] { tick(); });
}

void Session::manage_queue() {
    if (shutting_down_) return;  // torrents were stopped for shutdown: keep them stopped
    if (!queue_dirty_ && tick_count_ % 5 != 0) return;
    queue_dirty_ = false;
    std::vector<Torrent*> ts;
    std::vector<policy::QueueEntry> q;
    TimePoint t = now();
    for (auto& [id, tor] : torrents_) {
        policy::QueueEntry e;
        e.key = static_cast<u32>(ts.size());
        e.position = tor->queue_position();
        e.wants_download = tor->wants_download();
        e.user_paused = tor->user_paused();
        e.force_started = tor->force_started();
        e.stalled = settings_.smart_queue && tor->stalled(t);
        e.errored = tor->errored();
        e.checking = tor->checking();
        ts.push_back(tor.get());
        q.push_back(e);
    }
    policy::QueueLimits lim;
    lim.max_downloads = settings_.max_active_downloads;
    lim.max_seeds = settings_.max_active_seeds;
    lim.max_total = settings_.max_active_total;
    lim.skip_stalled = settings_.skip_slow_in_queue;
    auto active = policy::decide_queue(q, lim);
    for (size_t i = 0; i < ts.size(); ++i) ts[i]->set_active(active[i] && !vpn_down_);
}

void Session::check_network() {
    u64 fp = net::network_fingerprint();
    if (fp != net_fingerprint_) {
        net_fingerprint_ = fp;
        MN_INFO("session", "network changed");
        if (impl_->portmap) impl_->portmap->network_changed(now());
        for (auto& [id, t] : torrents_) t->on_network_changed();
    }
    // Kill switch: bound interface disappeared.
    if (!settings_.bind_interface.empty() && settings_.kill_switch) {
        bool present = false;
        for (const auto& itf : net::list_interfaces())
            if ((itf.name == settings_.bind_interface || itf.friendly_name == settings_.bind_interface) && itf.up) present = true;
        if (!present && !vpn_down_) {
            vpn_down_ = true;
            MN_WARN("session", "bound interface {} is gone: stopping all traffic", settings_.bind_interface);
            for (auto& [id, t] : torrents_) t->set_active(false);
            close_network();
            notice(Severity::problem, "Your VPN disconnected. Monsoon stopped all traffic until it's back.");
        } else if (present && vpn_down_) {
            vpn_down_ = false;
            open_network();
            queue_dirty_ = true;
            notice(Severity::good, "VPN is back. Torrents resumed.");
        }
    } else if (vpn_down_) {
        vpn_down_ = false;
        open_network();
        queue_dirty_ = true;
    }
}

void Session::check_schedule() {
    if (!settings_.alt_schedule) return;
    std::time_t tt = std::time(nullptr);
    std::tm lt{};
#ifdef _WIN32
    localtime_s(&lt, &tt);
#else
    localtime_r(&tt, &lt);
#endif
    int minute = lt.tm_hour * 60 + lt.tm_min;
    int day = (lt.tm_wday + 6) % 7;  // Monday = 0
    bool in_window = settings_.alt_from_minute <= settings_.alt_to_minute
                         ? minute >= settings_.alt_from_minute && minute < settings_.alt_to_minute
                         : minute >= settings_.alt_from_minute || minute < settings_.alt_to_minute;
    bool want = in_window && ((settings_.alt_days >> day) & 1);
    if (want != settings_.alt_speed) {
        Settings s = settings_;
        s.alt_speed = want;
        apply_settings_on_loop(s);
    }
}

void Session::scan_watch_folder() {
    if (!settings_.watch_folder_enabled || settings_.watch_folder.empty()) return;
    std::error_code ec;
    for (const auto& e : std::filesystem::directory_iterator(fs::to_path(settings_.watch_folder), ec)) {
        if (!e.is_regular_file(ec) || to_lower(fs::to_utf8(e.path().extension())) != ".torrent") continue;
        std::string path = fs::to_utf8(e.path());
        if (auto data = fs::read_file(path)) {
            AddRequest req;
            req.torrent_bytes = std::move(*data);
            req.unattended = true;
            Error err;
            auto info = TorrentInfo::parse_torrent(ByteSpan(req.torrent_bytes), err);
            if (info) add_on_loop(req, info, std::nullopt);
            std::filesystem::rename(e.path(), fs::to_path(path + ".added"), ec);
        }
    }
}

void Session::fetch_tracker_list() {
    if (settings_.tracker_list_url.empty() || !impl_->http) return;
    net::HttpRequest req;
    req.url = settings_.tracker_list_url;
    req.timeout = std::chrono::seconds(20);
    req.user_agent = http_user_agent();
    impl_->http->request(std::move(req), [this, alive = alive_](net::HttpResponse r) {
        if (!*alive || r.error || r.status != 200) return;
        auto res = pool_->merge_list(r.body, unix_now());
        (void)res;
        MN_INFO("boost", "tracker list refreshed ({} known trackers)", pool_->size());
    });
}

// ---------------------------------------------------------------------------
// Snapshot
// ---------------------------------------------------------------------------
void Session::request_publish() {
    if (publish_pending_) return;
    publish_pending_ = true;
    loop_->post([this, alive = alive_] {
        if (!*alive) return;
        publish_pending_ = false;
        publish_snapshot();
    });
}

void Session::fill_session_facts(SwarmFacts& f) const {
    TimePoint t = now();
    f.session_uptime = std::chrono::duration_cast<Seconds>(t - started_).count();
    f.listen_ok = listen_ok_;
    f.listen_error = listen_error_;
    f.listen_port = listen_port_;
    f.port_mapping_enabled = settings_.port_mapping;
    if (impl_->portmap) {
        auto st = impl_->portmap->status();
        f.port_mapped = st.any_mapped;
        if (!st.any_mapped) {
            for (const auto* ps : {&st.upnp, &st.pcp, &st.natpmp})
                if (!ps->error.empty()) {
                    f.port_mapping_error = ps->error;
                    break;
                }
        }
    }
    bool recent_incoming = last_incoming_ != TimePoint{} && t - last_incoming_ < std::chrono::minutes(30);
    u64 unsolicited = impl_->dht4 ? impl_->dht4->stats().unsolicited_queries_seen : 0;
    if (recent_incoming || unsolicited > 0) f.reachability = Reachability::open;
    else if (f.session_uptime > 600) f.reachability = Reachability::firewalled;
    else f.reachability = Reachability::unknown;
    f.network_down = !online_;
    f.vpn_binding_down = vpn_down_;
    if (proxy_peers()) f.proxy_error = proxy_error();
    if (disk_) {
        auto ds = disk_->stats();
        f.disk_bound = ds.disk_bound;
        f.disk_write_ms_p95 = ds.write_latency_p95_ms;
    }
    f.free_space = fs::free_space(settings_.download_dir).value_or(0);
    int downloads = 0;
    for (const auto& [id, tor] : torrents_)
        if (tor->active() && tor->wants_download()) ++downloads;
    f.active_downloads = downloads;
    f.active_download_slots = settings_.max_active_downloads;
}

void Session::publish_snapshot() {
    auto snap = std::make_shared<SessionSnapshot>();
    TimePoint t = now();
    snap->generation = ++generation_;
    snap->unix_time = unix_now();
    snap->down_rate = down_.smooth();
    snap->up_rate = up_.smooth();
    snap->down_history = down_hist_.values();
    snap->up_history = up_hist_.values();
    snap->session_downloaded = session_down_;
    snap->session_uploaded = session_up_;
    snap->down_limit = effective_down_limit();
    snap->up_limit = effective_up_limit();
    snap->alt_speed = settings_.alt_speed;
    std::optional<TorrentId> focus;
    {
        std::lock_guard lk(snap_mu_);
        focus = focus_;
    }
    for (auto& [id, tor] : torrents_) {
        snap->torrents.push_back(tor->row(t));
        if (focus && *focus == id) snap->focus = tor->detail(t);
    }
    auto& net = snap->net;
    net.listen_port = listen_port_;
    net.listen_ok = listen_ok_;
    net.listen_error = listen_error_;
    SwarmFacts f;
    fill_session_facts(f);
    net.reachability = f.reachability;
    if (last_incoming_ != TimePoint{}) net.last_incoming_ago = std::chrono::duration_cast<Seconds>(t - last_incoming_).count();
    if (impl_->portmap) {
        auto st = impl_->portmap->status();
        net.port_map = st.any_mapped ? PortMapState::mapped : PortMapState::discovering;
        if (!st.any_mapped && (st.upnp.state == tracker::PortMapState::failed || st.upnp.state == tracker::PortMapState::unsupported) &&
            st.pcp.state != tracker::PortMapState::discovering && st.natpmp.state != tracker::PortMapState::discovering)
            net.port_map = PortMapState::failed;
        net.port_map_text = st.summary;
    } else {
        net.port_map = PortMapState::disabled;
    }
    if (external_ip_) net.external_ip = external_ip_->to_string();
    if (impl_->dht4) {
        auto ds = impl_->dht4->stats();
        net.dht_nodes = static_cast<int>(ds.nodes_good + ds.nodes_questionable);
        net.dht_reachable = ds.unsolicited_queries_seen > 0;
    }
    if (impl_->dht6) {
        auto ds = impl_->dht6->stats();
        net.dht_nodes_v6 = static_cast<int>(ds.nodes_good + ds.nodes_questionable);
    }
    net.bound_interface = settings_.bind_interface;
    net.vpn_ok = !vpn_down_;
    net.online = online_;
    net.proxy = settings_.proxy.type != ProxyType::none;
    if (proxy_peers()) net.proxy_error = proxy_error();
    size_t conns = pending_.size();
    for (const auto& [id, tor] : torrents_) conns += tor->num_peers();
    net.connections = static_cast<int>(conns);
    net.connections_limit = settings_.max_connections;
    if (disk_) {
        auto ds = disk_->stats();
        snap->disk.disk_bound = ds.disk_bound;
        snap->disk.write_ms_p95 = ds.write_latency_p95_ms;
        snap->disk.read_ms_p95 = ds.read_latency_p95_ms;
        snap->disk.cache_bytes = ds.write_cache_bytes + ds.read_cache_bytes;
        snap->disk.hash_mb_s = ds.hash_rate / (1024.0 * 1024.0);
    }
    snap->disk.free_space = f.free_space;
    snap->disk.sha_impl = crypto::detail::sha_impl().sha1_name;
    snap->notices.assign(notices_.begin(), notices_.end());
    if (rss_) snap->rss = rss_->view();
    std::function<void()> listener;
    {
        std::lock_guard lk(snap_mu_);
        snap_ = std::move(snap);
        listener = listener_;
    }
    if (listener) listener();
}

std::shared_ptr<const SessionSnapshot> Session::snapshot() const {
    std::lock_guard lk(snap_mu_);
    return snap_ ? snap_ : std::make_shared<SessionSnapshot>();
}

void Session::set_snapshot_listener(std::function<void()> fn) {
    std::lock_guard lk(snap_mu_);
    listener_ = std::move(fn);
}

void Session::set_focus(std::optional<TorrentId> id) {
    {
        std::lock_guard lk(snap_mu_);
        focus_ = id;
    }
    run_on_loop([] {});
}

void Session::notice(Severity s, std::string text, std::optional<TorrentId> id) {
    Notice n;
    n.unix_time = unix_now();
    n.severity = s;
    n.text = std::move(text);
    n.torrent = id;
    notices_.push_back(std::move(n));
    if (notices_.size() > 50) notices_.pop_front();
}

// ---------------------------------------------------------------------------
// Persistence
// ---------------------------------------------------------------------------
void Session::load_state() {
    // Session state: listen port and tracker pool.
    if (auto d = fs::read_file(fs::join(opts_.state_dir, "session.dat"))) {
        BValue v;
        if (bdecode(ByteSpan(*d), v)) {
            if (auto p = v.get_int("listen-port")) listen_port_ = static_cast<u16>(*p);
            if (const BValue* pool = v.find("tracker-pool")) pool_->from_bencode(*pool);
        }
    }
    if (settings_.listen_port) listen_port_ = settings_.listen_port;
    if (settings_.ip_filter && !settings_.ip_filter_path.empty())
        if (auto d = fs::read_file(settings_.ip_filter_path)) ip_filter_.load(as_string_view(*d));
    // Torrents
    std::string dir = fs::join(opts_.state_dir, "torrents");
    std::error_code ec;
    for (const auto& e : std::filesystem::directory_iterator(fs::to_path(dir), ec)) {
        if (fs::to_utf8(e.path().extension()) != ".resume") continue;
        auto data = fs::read_file(fs::to_utf8(e.path()));
        if (!data) continue;
        Error err;
        auto rd = ResumeData::decode(ByteSpan(*data), &err);
        if (!rd) {
            MN_WARN("session", "skipping {}: {}", fs::to_utf8(e.path()), err.message());
            continue;
        }
        TorrentParams p;
        p.hashes = rd->hashes;
        p.save_path = rd->save_path.empty() ? settings_.download_dir : rd->save_path;
        p.name = rd->name;
        std::string tfile = fs::join(dir, rd->hashes.id().hex() + ".torrent");
        if (auto td = fs::read_file(tfile)) {
            Error perr;
            p.info = TorrentInfo::parse_torrent(ByteSpan(*td), perr);
        }
        p.resume = std::move(*rd);
        TorrentId id = p.hashes.id();
        auto t = std::make_unique<Torrent>(*this, std::move(p));
        {
            std::lock_guard lk(ids_mu_);
            ids_.insert(id);
        }
        torrents_[id] = std::move(t);
    }
    MN_INFO("session", "loaded {} torrents", torrents_.size());
}

void Session::save_resume(Torrent& t) {
    ResumeData r = t.resume_data();
    std::string path = fs::join(fs::join(opts_.state_dir, "torrents"), t.id().hex() + ".resume");
    if (Error e = fs::write_file_atomic(path, r.encode())) MN_WARN("session", "couldn't save {}: {}", path, e.message());
    t.clear_dirty();
}

void Session::save_session_state() {
    BValue v = BValue::make_dict();
    v.set("listen-port", static_cast<int>(listen_port_));
    v.set("tracker-pool", pool_->to_bencode());
    fs::write_file_atomic(fs::join(opts_.state_dir, "session.dat"), bencode(v));
    if (impl_->dht4) fs::write_file_atomic(fs::join(opts_.state_dir, "dht.dat"), ByteSpan(impl_->dht4->save_state()));
    if (impl_->dht6) fs::write_file_atomic(fs::join(opts_.state_dir, "dht6.dat"), ByteSpan(impl_->dht6->save_state()));
}

void Session::save_settings() {
    fs::write_file_atomic(fs::join(opts_.state_dir, "settings.json"), settings_to_json(settings_).dump());
}

// ---------------------------------------------------------------------------
// Client: adding and removing
// ---------------------------------------------------------------------------
AddPreview Session::preview(const AddRequest& req) {
    AddPreview pv;
    pv.free_space = fs::free_space(settings().download_dir).value_or(0);
    std::shared_ptr<TorrentInfo> info;
    Bytes bytes = req.torrent_bytes;
    std::string src(trim(req.source));
    if (bytes.empty() && !src.empty() && !looks_like_magnet(src) && !istarts_with(src, "http")) {
        auto d = fs::read_file(src);
        if (!d) {
            pv.error = "Couldn't read that file.";
            return pv;
        }
        bytes = std::move(*d);
    }
    if (!bytes.empty()) {
        Error err;
        info = TorrentInfo::parse_torrent(ByteSpan(bytes), err);
        if (!info) {
            pv.error = "That isn't a valid torrent file: " + err.message();
            return pv;
        }
        pv.ok = true;
        pv.has_metadata = true;
        pv.name = info->name();
        pv.size = info->content_size();
        pv.is_private = info->is_private();
        pv.comment = info->comment();
        pv.created_by = info->created_by();
        pv.info_hash = info->id().hex();
        for (size_t i = 0; i < info->files().size(); ++i) {
            const auto& f = info->files()[i];
            if (f.pad) continue;
            pv.files.push_back({static_cast<int>(i), f.path, f.size, 0, 4, is_media_path(f.path)});
        }
        for (const auto& t : info->trackers()) pv.trackers.push_back(t.url);
        if (settings().safety_scan) {
            std::vector<SafetyFile> sf;
            for (const auto& f : pv.files) sf.push_back({f.path, f.size});
            pv.safety = scan_files(pv.name, sf);
        }
        std::lock_guard lk(ids_mu_);
        pv.duplicate = ids_.count(info->id()) != 0;
        return pv;
    }
    if (istarts_with(src, "http")) {
        pv.ok = true;
        pv.name = "Torrent from " + src;
        return pv;
    }
    std::string why;
    auto m = MagnetLink::parse(src, &why);
    if (!m) {
        pv.error = src.empty() ? std::string() : "That doesn't look like a magnet link: " + why;
        return pv;
    }
    pv.ok = true;
    pv.is_magnet = true;
    pv.name = m->name;
    pv.trackers = m->trackers;
    pv.info_hash = m->hashes.id().hex();
    std::lock_guard lk(ids_mu_);
    pv.duplicate = ids_.count(m->hashes.id()) != 0;
    return pv;
}

Error Session::add(const AddRequest& req) {
    Bytes bytes = req.torrent_bytes;
    std::string src(trim(req.source));
    if (bytes.empty() && !src.empty() && !looks_like_magnet(src) && !istarts_with(src, "http")) {
        auto d = fs::read_file(src);
        if (!d) return Error(Errc::file_not_found, src);
        bytes = std::move(*d);
    }
    if (!bytes.empty()) {
        Error err;
        auto info = TorrentInfo::parse_torrent(ByteSpan(bytes), err);
        if (!info) return err;
        {
            std::lock_guard lk(ids_mu_);
            if (ids_.count(info->id())) return Error(Errc::invalid_argument, "this torrent is already in your list");
        }
        AddRequest r = req;
        run_on_loop([this, r, info] { add_on_loop(r, info, std::nullopt); });
        return {};
    }
    if (istarts_with(src, "http")) {
        AddRequest r = req;
        run_on_loop([this, r, src] {
            net::HttpRequest hr;
            hr.url = src;
            hr.timeout = std::chrono::seconds(30);
            hr.max_body = kMaxTorrentFileSize;
            hr.user_agent = http_user_agent();  // some sites refuse requests without one
            impl_->http->request(std::move(hr), [this, r, src, alive = alive_](net::HttpResponse resp) {
                if (!*alive) return;
                auto report = [&](Error e) {
                    if (r.on_fetched) r.on_fetched(std::move(e));
                };
                if (resp.error || resp.status != 200) {
                    std::string why = resp.error ? resp.error.message() : std::format("the server answered HTTP {}", resp.status);
                    MN_WARN("session", "downloading {} failed: {}", src, why);
                    notice(Severity::problem, std::format("Couldn't download the torrent from {}: {}", src, why));
                    return report(Error(Errc::http_error, why));
                }
                // Some servers redirect to magnet links.
                if (resp.final_url.rfind("magnet:", 0) == 0) {
                    AddRequest m = r;
                    m.source = resp.final_url;
                    m.on_fetched = {};
                    Error e = add(m);
                    if (e && e.message().find("already in your list") != std::string::npos) e = {};
                    return report(e);
                }
                Error err;
                auto info = TorrentInfo::parse_torrent(as_bytes(resp.body), err);
                if (!info) {
                    notice(Severity::problem, "The downloaded file isn't a torrent: " + err.message());
                    return report(Error(Errc::protocol_error, "not a torrent file"));
                }
                Error e = add_on_loop(r, info, std::nullopt);
                if (e && e.detail == "duplicate") e = {};  // already in the list: fine
                request_publish();
                report(e);
            });
        });
        return {};
    }
    std::string why;
    auto m = MagnetLink::parse(src, &why);
    if (!m) return Error(Errc::invalid_argument, "not a magnet link: " + why);
    {
        std::lock_guard lk(ids_mu_);
        if (ids_.count(m->hashes.id())) return Error(Errc::invalid_argument, "this torrent is already in your list");
    }
    AddRequest r = req;
    run_on_loop([this, r, m] { add_on_loop(r, nullptr, m); });
    return {};
}

Error Session::add_on_loop(AddRequest req, std::shared_ptr<TorrentInfo> info, std::optional<MagnetLink> magnet) {
    TorrentParams p;
    if (info) {
        p.hashes = info->info_hashes();
        p.info = info;
        p.name = info->name();
    } else if (magnet) {
        p.hashes = magnet->hashes;
        p.name = magnet->name;
        for (const auto& t : magnet->trackers) p.trackers.push_back({t});
        p.web_seeds = magnet->web_seeds;
        for (const auto& pe : magnet->peers)
            if (auto ep = Endpoint::parse(pe)) p.peers.push_back(*ep);
        p.select_only = magnet->select_only;
    } else {
        return Error(Errc::invalid_argument);
    }
    TorrentId id = p.hashes.id();
    if (torrents_.count(id)) return Error(Errc::invalid_argument, "duplicate");
    p.save_path = req.save_path.empty() ? (settings_.use_incomplete_dir && !settings_.incomplete_dir.empty() ? settings_.incomplete_dir
                                                                                                             : settings_.download_dir)
                                        : req.save_path;
    p.paused = req.paused || settings_.start_paused;
    // Nobody looked at torrents that RSS rules or the watch folder add: hold
    // them if the safety scan flags them (now, or once a magnet's metadata arrives).
    if (req.unattended && settings_.safety_scan) {
        std::string why;
        if (info && unsafe_contents(*info, why)) {
            p.paused = true;
            notice(Severity::problem, std::format("Paused “{}” before downloading: {}", p.name, why), id);
        } else if (!info) {
            hold_if_unsafe_.insert(id);
        }
    }
    p.sequential = req.sequential;
    p.category = req.category;
    p.file_priorities = req.file_priorities;
    if (!p.select_only.empty() && p.file_priorities.empty()) {
        // BEP 53: only the listed files (applied once metadata arrives).
        int mx = *std::max_element(p.select_only.begin(), p.select_only.end());
        p.file_priorities.assign(static_cast<size_t>(mx) + 1, 0);
        for (int i : p.select_only) p.file_priorities[static_cast<size_t>(i)] = 4;
    }
    p.added_time = unix_now();
    int maxpos = -1;
    for (const auto& [tid, t] : torrents_) maxpos = std::max(maxpos, t->queue_position());
    p.queue_position = maxpos + 1;
    if (info) fs::write_file_atomic(fs::join(fs::join(opts_.state_dir, "torrents"), id.hex() + ".torrent"), info->to_torrent_file());
    auto t = std::make_unique<Torrent>(*this, std::move(p));
    {
        std::lock_guard lk(ids_mu_);
        ids_.insert(id);
    }
    MN_INFO("session", "added {}", t->name());
    Torrent* raw = t.get();
    torrents_[id] = std::move(t);
    save_resume(*raw);
    queue_dirty_ = true;
    manage_queue();
    return {};
}

bool Session::unsafe_contents(const TorrentInfo& info, std::string& why) const {
    std::vector<SafetyFile> files;
    for (const auto& f : info.files())
        if (!f.pad) files.push_back({f.path, f.size});
    for (const auto& n : scan_files(info.name(), files))
        if (n.severity == Severity::problem) {
            why = n.title;
            return true;
        }
    return false;
}

void Session::on_metadata_received(Torrent& t) {
    if (hold_if_unsafe_.erase(t.id()) && t.info()) {
        std::string why;
        if (unsafe_contents(*t.info(), why)) {
            t.pause();
            notice(Severity::problem, std::format("Paused “{}”: {}", t.name(), why), t.id());
        }
    }
    if (t.info()) fs::write_file_atomic(fs::join(fs::join(opts_.state_dir, "torrents"), t.id().hex() + ".torrent"), t.info()->to_torrent_file());
    save_resume(t);
    queue_dirty_ = true;
}

void Session::on_seed_goal(Torrent& t) {
    switch (settings_.seed_goal_action) {
        case SeedGoalAction::pause: t.pause(); break;
        case SeedGoalAction::remove: remove_on_loop(t.id(), false); break;
        case SeedGoalAction::remove_with_files: remove_on_loop(t.id(), true); break;
    }
}

void Session::remove_on_loop(const TorrentId& id, bool delete_files) {
    auto it = torrents_.find(id);
    if (it == torrents_.end()) return;
    std::string dir = fs::join(opts_.state_dir, "torrents");
    fs::remove(fs::join(dir, id.hex() + ".resume"));
    fs::remove(fs::join(dir, id.hex() + ".torrent"));
    std::shared_ptr<Torrent> keep(std::move(it->second));
    torrents_.erase(it);
    {
        std::lock_guard lk(ids_mu_);
        ids_.erase(id);
    }
    keep->remove(delete_files, [keep] {});
    queue_dirty_ = true;
    request_publish();
}

Torrent* Session::find(const TorrentId& id) {
    auto it = torrents_.find(id);
    return it == torrents_.end() ? nullptr : it->second.get();
}

void Session::with_torrent(const TorrentId& id, std::function<void(Torrent&)> fn) {
    run_on_loop([this, id, fn = std::move(fn)] {
        if (Torrent* t = find(id)) {
            fn(*t);
            save_resume(*t);
            request_publish();
        }
    });
}

void Session::remove(const TorrentId& id, bool delete_files) {
    run_on_loop([this, id, delete_files] { remove_on_loop(id, delete_files); });
}
void Session::pause(const TorrentId& id) {
    with_torrent(id, [](Torrent& t) { t.pause(); });
}
void Session::resume(const TorrentId& id) {
    with_torrent(id, [](Torrent& t) { t.resume(); });
}
void Session::force_start(const TorrentId& id) {
    with_torrent(id, [this](Torrent& t) {
        t.force_start();
        queue_dirty_ = true;
    });
}
void Session::recheck(const TorrentId& id) {
    with_torrent(id, [](Torrent& t) { t.recheck(); });
}
void Session::reannounce(const TorrentId& id) {
    with_torrent(id, [](Torrent& t) { t.reannounce(true); });
}
void Session::pause_all() {
    run_on_loop([this] {
        for (auto& [id, t] : torrents_) t->pause();
    });
}
void Session::resume_all() {
    run_on_loop([this] {
        for (auto& [id, t] : torrents_)
            if (t->user_paused()) t->resume();
    });
}
void Session::queue_move(const TorrentId& id, int delta) {
    run_on_loop([this, id, delta] {
        std::vector<Torrent*> order;
        for (auto& [tid, t] : torrents_) order.push_back(t.get());
        std::sort(order.begin(), order.end(), [](Torrent* a, Torrent* b) { return a->queue_position() < b->queue_position(); });
        auto it = std::find_if(order.begin(), order.end(), [&](Torrent* t) { return t->id() == id; });
        if (it == order.end()) return;
        Torrent* me = *it;
        order.erase(it);
        long pos = static_cast<long>(std::distance(order.begin(), it));
        long np = delta == INT_MIN ? 0 : delta == INT_MAX ? static_cast<long>(order.size()) : std::clamp<long>(pos + delta, 0, static_cast<long>(order.size()));
        order.insert(order.begin() + np, me);
        for (size_t i = 0; i < order.size(); ++i) order[i]->set_queue_position(static_cast<int>(i));
        queue_dirty_ = true;
    });
}
void Session::set_file_priorities(const TorrentId& id, std::vector<u8> priorities) {
    with_torrent(id, [priorities](Torrent& t) { t.set_file_priorities(priorities); });
}
void Session::set_sequential(const TorrentId& id, bool on) {
    with_torrent(id, [on](Torrent& t) { t.set_sequential(on); });
}
void Session::stream_file(const TorrentId& id, int file_index) {
    with_torrent(id, [file_index](Torrent& t) { t.stream_file(file_index); });
}
void Session::set_limits(const TorrentId& id, i64 down, i64 up) {
    with_torrent(id, [down, up](Torrent& t) { t.set_limits(down, up); });
}
void Session::move_storage(const TorrentId& id, std::string path) {
    with_torrent(id, [path](Torrent& t) { t.move_storage(path); });
}
void Session::add_trackers(const TorrentId& id, std::vector<std::string> urls) {
    with_torrent(id, [urls](Torrent& t) { t.add_trackers(urls, false); });
}
void Session::set_category(const TorrentId& id, std::string category) {
    with_torrent(id, [category](Torrent& t) { t.set_category(category); });
}

void Session::apply_fix(std::optional<TorrentId> id, FixKind fix) {
    run_on_loop([this, id, fix] {
        switch (fix) {
            case FixKind::enable_port_mapping: {
                Settings s = settings_;
                s.port_mapping = true;
                apply_settings_on_loop(s);
                return;
            }
            case FixKind::disable_alt_speed: {
                Settings s = settings_;
                s.alt_speed = false;
                s.alt_schedule = false;
                apply_settings_on_loop(s);
                return;
            }
            case FixKind::remove_download_limit:
                if (!id || (find(*id) && settings_.down_limit > 0)) {
                    Settings s = settings_;
                    s.down_limit = 0;
                    apply_settings_on_loop(s);
                }
                break;
            case FixKind::raise_upload_limit:
                if (settings_.up_limit > 0 && settings_.up_limit < 100 * 1024) {
                    Settings s = settings_;
                    s.up_limit = 0;
                    apply_settings_on_loop(s);
                }
                break;
            case FixKind::raise_connection_limit: {
                Settings s = settings_;
                s.max_connections = std::min(s.max_connections * 2, 4000);
                apply_settings_on_loop(s);
                break;
            }
            case FixKind::enable_dht: {
                Settings s = settings_;
                s.enable_dht = true;
                apply_settings_on_loop(s);
                return;
            }
            default:
                break;
        }
        if (id)
            if (Torrent* t = find(*id)) t->apply_fix(fix);
    });
}

Settings Session::settings() const {
    std::lock_guard lk(settings_mu_);
    return settings_copy_;
}

void Session::apply_settings(const Settings& s) {
    Settings copy = s;
    sanitize(copy);
    run_on_loop([this, copy] { apply_settings_on_loop(copy); });
}

void Session::apply_settings_on_loop(const Settings& s) {
    Settings old = settings_;
    settings_ = s;
    {
        std::lock_guard lk(settings_mu_);
        settings_copy_ = s;
    }
    down_lim_.set_limit(global_down_, effective_down_limit());
    up_lim_.set_limit(global_up_, effective_up_limit());
    if (impl_->utp4) impl_->utp4->set_accepting(s.enable_utp);
    if (impl_->utp6) impl_->utp6->set_accepting(s.enable_utp);
    bool reopen = old.listen_port != s.listen_port || old.enable_dht != s.enable_dht || old.enable_lsd != s.enable_lsd ||
                  old.port_mapping != s.port_mapping || old.bind_interface != s.bind_interface;
    if (reopen) {
        if (old.listen_port != s.listen_port) listen_port_ = s.listen_port;
        open_network();
        for (auto& [id, t] : torrents_) {
            t->on_settings_changed();
            t->on_network_changed();
        }
    } else {
        for (auto& [id, t] : torrents_) t->on_settings_changed();
    }
    {
        const ProxySettings &a = old.proxy, &b = s.proxy;
        bool proxy_changed = a.type != b.type || a.host != b.host || a.port != b.port || a.user != b.user ||
                             a.password != b.password || a.peers != b.peers || a.trackers != b.trackers;
        if (proxy_changed) {
            proxy_fail_streak_ = 0;
            apply_http_proxy();
            // Peers connected around the proxy (or through the old one) reconnect the new way.
            if (a.type != b.type || a.host != b.host || a.port != b.port || a.peers != b.peers)
                for (auto& [id, t] : torrents_) t->drop_peers("proxy settings changed");
        }
    }
    if (s.ip_filter && (!old.ip_filter || old.ip_filter_path != s.ip_filter_path)) {
        ip_filter_.clear();
        if (auto d = fs::read_file(s.ip_filter_path)) ip_filter_.load(as_string_view(*d));
    }
    queue_dirty_ = true;
    save_settings();
}

void Session::set_alt_speed(bool on) {
    run_on_loop([this, on] {
        Settings s = settings_;
        s.alt_speed = on;
        apply_settings_on_loop(s);
    });
}

std::string Session::export_torrent(const TorrentId& id) {
    auto d = fs::read_file(fs::join(fs::join(opts_.state_dir, "torrents"), id.hex() + ".torrent"));
    return d ? to_string(ByteSpan(*d)) : std::string();
}

std::string Session::file_path(const TorrentId& id, int file_index) {
    // Shared state: if the wait times out, the posted task still runs later.
    struct Wait {
        std::mutex m;
        std::condition_variable cv;
        bool done = false;
        std::string out;
    };
    auto w = std::make_shared<Wait>();
    loop_->post([this, w, id, file_index] {
        std::string path;
        if (Torrent* t = find(id)) path = t->file_path(file_index);
        std::lock_guard lk(w->m);
        w->out = std::move(path);
        w->done = true;
        w->cv.notify_all();
    });
    std::unique_lock lk(w->m);
    w->cv.wait_for(lk, std::chrono::seconds(2), [&] { return w->done; });
    std::string out = w->out;
#ifdef _WIN32
    for (char& c : out)
        if (c == '/') c = '\\';
#endif
    return out;
}

// --- RSS (calls from the UI / agent threads, run on the network thread) ---

namespace {
// Runs fn on the loop and waits briefly for its result (never call from the loop thread).
template <class T, class F>
T run_sync(net::EventLoop& loop, F fn, T fallback) {
    struct Wait {
        std::mutex m;
        std::condition_variable cv;
        bool done = false;
        T out;
    };
    auto w = std::make_shared<Wait>();
    w->out = std::move(fallback);
    loop.post([w, fn]() mutable {
        T r = fn();
        std::lock_guard lk(w->m);
        w->out = std::move(r);
        w->done = true;
        w->cv.notify_all();
    });
    std::unique_lock lk(w->m);
    w->cv.wait_for(lk, std::chrono::seconds(3), [&] { return w->done; });
    return w->out;
}
}  // namespace

Error Session::rss_add_feed(const std::string& url) {
    return run_sync(*loop_, [this, url] {
        if (!rss_) return Error(Errc::aborted, "Monsoon is shutting down");
        Error e = rss_->add_feed(url, unix_now());
        request_publish();
        return e;
    }, Error(Errc::timed_out, "Monsoon is busy; try again"));
}
void Session::rss_remove_feed(const std::string& url) {
    run_on_loop([this, url] {
        if (rss_) rss_->remove_feed(url);
        request_publish();
    });
}
void Session::rss_refresh(const std::string& url) {
    run_on_loop([this, url] {
        if (rss_) rss_->refresh(url, unix_now());
        request_publish();
    });
}
void Session::rss_set_feed_enabled(const std::string& url, bool on) {
    run_on_loop([this, url, on] {
        if (rss_) rss_->set_feed_enabled(url, on);
        request_publish();
    });
}
Error Session::rss_set_rule(const RssRule& rule, const std::string& old_name) {
    return run_sync(*loop_, [this, rule, old_name] {
        if (!rss_) return Error(Errc::aborted, "Monsoon is shutting down");
        Error e = rss_->set_rule(rule, old_name);
        request_publish();
        return e;
    }, Error(Errc::timed_out, "Monsoon is busy; try again"));
}
void Session::rss_remove_rule(const std::string& name) {
    run_on_loop([this, name] {
        if (rss_) rss_->remove_rule(name);
        request_publish();
    });
}
Error Session::rss_download(const std::string& feed_url, const std::string& item_key) {
    return run_sync(*loop_, [this, feed_url, item_key] {
        if (!rss_) return Error(Errc::aborted, "Monsoon is shutting down");
        Error e = rss_->download(feed_url, item_key);
        request_publish();
        return e;
    }, Error(Errc::timed_out, "Monsoon is busy; try again"));
}
int Session::rss_download_matching(const std::string& rule_name) {
    return run_sync(*loop_, [this, rule_name] {
        int n = rss_ ? rss_->download_matching(rule_name) : 0;
        request_publish();
        return n;
    }, 0);
}

std::unique_ptr<Client> make_session_client(const std::string& state_dir, const std::string& download_dir, std::string& error) {
    SessionOptions o;
    o.state_dir = state_dir;
    o.default_download_dir = download_dir;
    Error e;
    auto s = Session::create(o, e);
    if (!s) error = e.message();
    return s;
}

}  // namespace mn::engine
