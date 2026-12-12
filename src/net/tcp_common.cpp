// Platform-independent parts of TcpSocket / TcpListener: state machine,
// callback delivery, multi-address connects and the proxy handshake.
#include "base/log.hpp"
#include "net/detail/tcp_impl.hpp"
#include "net/event_loop.hpp"
#include "net/resolver.hpp"

namespace mn::net {

// ---------------------------------------------------------------------------
// TcpSocket facade

TcpSocket::TcpSocket(EventLoop& loop) : loop_(loop), impl_(std::make_shared<detail::TcpImpl>(loop.core())) {}
TcpSocket::TcpSocket(EventLoop& loop, std::shared_ptr<detail::TcpImpl> impl) : loop_(loop), impl_(std::move(impl)) {}
TcpSocket::~TcpSocket() { impl_->owner_gone(); }

void TcpSocket::connect(const Endpoint& to, ConnectHandler cb, ConnectOptions opts) {
    impl_->connect_ep(to, std::move(cb), std::move(opts));
}
void TcpSocket::connect(const std::string& host, u16 port, ConnectHandler cb, ConnectOptions opts) {
    impl_->connect_host(host, port, std::move(cb), std::move(opts));
}
void TcpSocket::read_some(MutByteSpan buf, IoHandler cb) { impl_->read_some(buf, std::move(cb)); }
void TcpSocket::write(ByteSpan data, IoHandler cb) { impl_->write(data, std::move(cb)); }
void TcpSocket::close() { impl_->close(); }
bool TcpSocket::is_open() const {
    using St = detail::TcpImpl::St;
    return impl_->st != St::idle && impl_->st != St::closed;
}
bool TcpSocket::is_connected() const { return impl_->st == detail::TcpImpl::St::connected; }
std::optional<Endpoint> TcpSocket::local_endpoint() const { return detail::local_endpoint_of(impl_->sock); }
std::optional<Endpoint> TcpSocket::remote_endpoint() const {
    if (impl_->via_proxy) return impl_->st == detail::TcpImpl::St::connected ? impl_->target_ep : std::nullopt;
    return detail::remote_endpoint_of(impl_->sock);
}
Error TcpSocket::set_nodelay(bool on) { return impl_->set_nodelay(on); }
Error TcpSocket::set_buffer_sizes(int r, int s) { return impl_->set_buffer_sizes(r, s); }

// ---------------------------------------------------------------------------
// TcpListener facade

TcpListener::TcpListener(EventLoop& loop) : impl_(std::make_shared<detail::ListenerImpl>(loop.core())) {}
TcpListener::~TcpListener() { impl_->owner_gone(); }
Error TcpListener::listen(const Endpoint& at, int backlog) { return impl_->listen(at, backlog); }
void TcpListener::accept(AcceptHandler cb) { impl_->accept(std::move(cb)); }
void TcpListener::close() { impl_->close(); }
bool TcpListener::is_open() const { return impl_->sock != detail::kInvalidSocket && !impl_->closed; }
std::optional<Endpoint> TcpListener::local_endpoint() const { return detail::local_endpoint_of(impl_->sock); }

namespace detail {

// ---------------------------------------------------------------------------
// TcpImpl common

void TcpImpl::post_error(std::function<void()> fn) {
    auto self = std::static_pointer_cast<TcpImpl>(shared_from_this());
    core.post([self, fn = std::move(fn)] {
        if (self->owner_alive) fn();
    });
}

void TcpImpl::apply_options() {
    if (sock == kInvalidSocket) return;
    if (opt_nodelay >= 0) (void)set_int_option(sock, IPPROTO_TCP, TCP_NODELAY, opt_nodelay, "TCP_NODELAY");
    if (opt_rcvbuf > 0 || opt_sndbuf > 0) (void)detail::set_buffer_sizes(sock, opt_rcvbuf, opt_sndbuf);
}

Error TcpImpl::set_nodelay(bool on) {
    opt_nodelay = on ? 1 : 0;
    if (sock == kInvalidSocket) return {};
    return set_int_option(sock, IPPROTO_TCP, TCP_NODELAY, opt_nodelay, "TCP_NODELAY");
}

Error TcpImpl::set_buffer_sizes(int r, int s) {
    if (r < 0 || s < 0) return Error(Errc::invalid_argument, "negative buffer size");
    if (r > 0) opt_rcvbuf = r;
    if (s > 0) opt_sndbuf = s;
    if (sock == kInvalidSocket) return {};
    return detail::set_buffer_sizes(sock, r, s);
}

void TcpImpl::connect_ep(const Endpoint& to, TcpSocket::ConnectHandler cb, ConnectOptions o) {
    if (st != St::idle) {
        post_error([cb = std::move(cb)] {
            if (cb) cb(Error(Errc::invalid_argument, "TcpSocket::connect on a socket that was already used"));
        });
        return;
    }
    opts = std::move(o);
    connect_cb = std::move(cb);
    Counters::add(core.ctr.tcp_connect_attempts);
    target_ep = Endpoint(to.addr.unmapped(), to.port);
    target_host = target_ep->addr.to_string();
    target_port = to.port;
    if (opts.bind_address && !opts.proxy) {
        if (opts.bind_address->is_v4() != target_ep->is_v4()) {
            st = St::connecting;
            finish_connect(Error(Errc::invalid_argument, "bind address family does not match the destination"));
            return;
        }
    }
    st = St::connecting;
    if (opts.proxy && opts.proxy->enabled()) {
        via_proxy = true;
        if (auto ip = IpAddress::parse(opts.proxy->host)) {
            targets = {Endpoint(ip->unmapped(), opts.proxy->port)};
            start_attempt();
            return;
        }
        st = St::resolving;
        auto self = std::static_pointer_cast<TcpImpl>(shared_from_this());
        resolve_id = core.internal_resolver().resolve(
            opts.proxy->host, opts.proxy->port, [self](Error e, std::vector<Endpoint> eps) {
                self->resolve_id = 0;
                if (self->st != St::resolving) return;
                if (e) {
                    Counters::add(self->core.ctr.proxy_failures);
                    self->finish_connect(Error(e.code, e.sys, "resolving proxy " + self->opts.proxy->host + ": " + e.detail));
                    return;
                }
                self->st = St::connecting;
                self->targets = std::move(eps);
                self->start_attempt();
            });
        return;
    }
    targets = {*target_ep};
    start_attempt();
}

void TcpImpl::connect_host(const std::string& host, u16 port, TcpSocket::ConnectHandler cb, ConnectOptions o) {
    if (auto lit = IpAddress::parse(host)) {
        connect_ep(Endpoint(*lit, port), std::move(cb), std::move(o));
        return;
    }
    if (st != St::idle) {
        post_error([cb = std::move(cb)] {
            if (cb) cb(Error(Errc::invalid_argument, "TcpSocket::connect on a socket that was already used"));
        });
        return;
    }
    opts = std::move(o);
    connect_cb = std::move(cb);
    Counters::add(core.ctr.tcp_connect_attempts);
    target_host = host;
    target_port = port;
    target_ep.reset();
    bool proxied = opts.proxy && opts.proxy->enabled();
    via_proxy = proxied;
    if (proxied && opts.proxy->proxy_hostname_lookups) {
        // The proxy resolves the name; we only need the proxy's own address.
        st = St::connecting;
        if (auto ip = IpAddress::parse(opts.proxy->host)) {
            targets = {Endpoint(ip->unmapped(), opts.proxy->port)};
            start_attempt();
            return;
        }
        st = St::resolving;
        auto self = std::static_pointer_cast<TcpImpl>(shared_from_this());
        resolve_id = core.internal_resolver().resolve(
            opts.proxy->host, opts.proxy->port, [self](Error e, std::vector<Endpoint> eps) {
                self->resolve_id = 0;
                if (self->st != St::resolving) return;
                if (e) {
                    Counters::add(self->core.ctr.proxy_failures);
                    self->finish_connect(Error(e.code, e.sys, "resolving proxy " + self->opts.proxy->host + ": " + e.detail));
                    return;
                }
                self->st = St::connecting;
                self->targets = std::move(eps);
                self->start_attempt();
            });
        return;
    }
    // Resolve the target locally.
    st = St::resolving;
    auto self = std::static_pointer_cast<TcpImpl>(shared_from_this());
    resolve_id = core.internal_resolver().resolve(host, port, [self](Error e, std::vector<Endpoint> eps) {
        self->resolve_id = 0;
        if (self->st != St::resolving) return;
        if (e) {
            self->finish_connect(e);
            return;
        }
        if (self->opts.bind_address) {
            bool v4 = self->opts.bind_address->is_v4();
            std::erase_if(eps, [v4](const Endpoint& ep) { return ep.is_v4() != v4; });
            if (eps.empty()) {
                self->finish_connect(Error(Errc::address_not_available, "host has no address in the bind address family"));
                return;
            }
        }
        if (self->via_proxy) {
            // Proxy without remote DNS: connect the proxy to the first address.
            self->target_ep = eps.front();
            self->target_host = eps.front().addr.to_string();
            self->st = St::connecting;
            if (auto ip = IpAddress::parse(self->opts.proxy->host)) {
                self->targets = {Endpoint(ip->unmapped(), self->opts.proxy->port)};
                self->start_attempt();
                return;
            }
            self->st = St::resolving;
            self->resolve_id = self->core.internal_resolver().resolve(
                self->opts.proxy->host, self->opts.proxy->port, [self](Error e2, std::vector<Endpoint> peps) {
                    self->resolve_id = 0;
                    if (self->st != St::resolving) return;
                    if (e2) {
                        Counters::add(self->core.ctr.proxy_failures);
                        self->finish_connect(
                            Error(e2.code, e2.sys, "resolving proxy " + self->opts.proxy->host + ": " + e2.detail));
                        return;
                    }
                    self->st = St::connecting;
                    self->targets = std::move(peps);
                    self->start_attempt();
                });
            return;
        }
        self->st = St::connecting;
        self->targets = std::move(eps);
        self->start_attempt();
    });
}

void TcpImpl::start_attempt() {
    while (target_idx < targets.size()) {
        const Endpoint& ep = targets[target_idx];
        Error e;
        if (opts.bind_address && opts.bind_address->is_v4() != ep.is_v4()) {
            e = Error(Errc::address_not_available, "bind address family does not match " + ep.to_string());
        } else {
            e = start_connect(ep);
        }
        if (!e) return;  // in progress
        if (sock != kInvalidSocket) close_native();
        last_connect_error = std::move(e);
        ++target_idx;
    }
    Error e = last_connect_error ? last_connect_error : Error(Errc::host_unreachable, "no address to connect to");
    if (via_proxy) {
        Counters::add(core.ctr.proxy_failures);
        e.detail = "connecting to proxy " + opts.proxy->host + ":" + std::to_string(opts.proxy->port) +
                   (e.detail.empty() ? "" : ": " + e.detail);
        if (e.code != Errc::aborted) e.code = Errc::proxy_error;
    }
    finish_connect(std::move(e));
}

void TcpImpl::connect_attempt_failed(Error e) {
    if (sock != kInvalidSocket) close_native();
    if (e.detail.empty() && target_idx < targets.size()) e.detail = "connecting to " + targets[target_idx].to_string();
    last_connect_error = std::move(e);
    ++target_idx;
    start_attempt();
}

void TcpImpl::on_raw_connect_done(Error e) {
    if (st != St::connecting) return;
    if (e) {
        connect_attempt_failed(std::move(e));
        return;
    }
    if (via_proxy) {
        begin_proxy_handshake();
        return;
    }
    st = St::connected;
    finish_connect({});
}

void TcpImpl::finish_connect(Error e) {
    if (e) {
        if (sock != kInvalidSocket) close_native();
        st = St::closed;
    } else {
        st = St::connected;
    }
    connect_result = std::move(e);
    core.schedule(*this);
}

void TcpImpl::begin_proxy_handshake() {
    st = St::handshaking;
    hs = std::make_unique<ProxyHandshake>(*opts.proxy, target_host, target_port);
    if (hs->failed()) {
        Counters::add(core.ctr.proxy_failures);
        hs.reset();
        finish_connect(Error(Errc::invalid_argument, "invalid proxy target " + target_host));
        return;
    }
    hs_step();
}

void TcpImpl::hs_step() {
    if (st != St::handshaking || !hs) return;
    hs_out = hs->take_output();
    if (!hs_out.empty()) {
        w_active = true;
        wbuf = hs_out;
        wdone = 0;
        wcb = [this](Error e, size_t) {
            if (e) {
                Counters::add(core.ctr.proxy_failures);
                hs.reset();
                finish_connect(Error(e.code == Errc::aborted ? Errc::aborted : Errc::proxy_error, e.sys,
                                     "sending to proxy: " + e.message()));
                return;
            }
            hs_step();
        };
        kick_write();
        return;
    }
    if (hs->done()) {
        hs.reset();
        hs_in.clear();
        hs_out.clear();
        finish_connect({});
        return;
    }
    size_t want = hs->bytes_wanted();
    if (want == 0) {
        Counters::add(core.ctr.proxy_failures);
        hs.reset();
        finish_connect(Error(Errc::proxy_error, "proxy handshake stalled"));
        return;
    }
    hs_in.assign(want, 0);
    hs_have = 0;
    hs_read_more();
}

void TcpImpl::hs_read_more() {
    r_active = true;
    rbuf = MutByteSpan(hs_in.data() + hs_have, hs_in.size() - hs_have);
    rcb = [this](Error e, size_t n) {
        if (e) {
            Counters::add(core.ctr.proxy_failures);
            hs.reset();
            if (e.code == Errc::eof) e = Error(Errc::proxy_error, "proxy closed the connection during the handshake");
            else if (e.code != Errc::aborted) e = Error(Errc::proxy_error, e.sys, "reading from proxy: " + e.message());
            finish_connect(std::move(e));
            return;
        }
        hs_have += n;
        if (hs_have < hs_in.size()) {
            hs_read_more();
            return;
        }
        if (Error fe = hs->feed(hs_in)) {
            Counters::add(core.ctr.proxy_failures);
            hs.reset();
            finish_connect(std::move(fe));
            return;
        }
        hs_step();
    };
    kick_read();
}

void TcpImpl::read_some(MutByteSpan buf, TcpSocket::IoHandler cb) {
    if (r_active) {
        post_error([cb = std::move(cb)] {
            if (cb) cb(Error(Errc::invalid_argument, "a read is already pending"), 0);
        });
        return;
    }
    r_active = true;
    rbuf = buf;
    rcb = std::move(cb);
    if (st != St::connected) {
        r_deferred = st == St::closed ? Error(Errc::aborted, "socket closed")
                                      : Error(Errc::invalid_argument, "socket not connected");
        core.schedule(*this);
        return;
    }
    if (buf.empty()) {
        r_deferred = Error(Errc::invalid_argument, "empty read buffer");
        core.schedule(*this);
        return;
    }
    kick_read();
}

void TcpImpl::write(ByteSpan data, TcpSocket::IoHandler cb) {
    if (w_active) {
        post_error([cb = std::move(cb)] {
            if (cb) cb(Error(Errc::invalid_argument, "a write is already pending"), 0);
        });
        return;
    }
    w_active = true;
    wbuf = data;
    wdone = 0;
    wcb = std::move(cb);
    if (st != St::connected) {
        w_deferred = st == St::closed ? Error(Errc::aborted, "socket closed")
                                      : Error(Errc::invalid_argument, "socket not connected");
        core.schedule(*this);
        return;
    }
    if (data.empty()) {
        w_deferred = Error{};
        core.schedule(*this);
        return;
    }
    kick_write();
}

void TcpImpl::complete_read(Error e, size_t n) {
    r_active = false;
    auto cb = std::move(rcb);
    rcb = nullptr;
    rbuf = {};
    if (n) Counters::add(core.ctr.tcp_bytes_in, n);
    if (e && e.code != Errc::eof && e.code != Errc::aborted) Counters::add(core.ctr.tcp_read_errors);
    if (cb) cb(std::move(e), n);
}

void TcpImpl::complete_write(Error e) {
    w_active = false;
    auto cb = std::move(wcb);
    wcb = nullptr;
    size_t n = wdone;
    wbuf = {};
    wdone = 0;
    if (e && e.code != Errc::aborted) Counters::add(core.ctr.tcp_write_errors);
    if (cb) cb(std::move(e), n);
}

void TcpImpl::close() {
    if (st == St::closed) return;
    const bool connecting = st == St::resolving || st == St::connecting || st == St::handshaking;
    const bool handshaking = st == St::handshaking;
    if (resolve_id) {
        core.internal_resolver().cancel(resolve_id);
        resolve_id = 0;
    }
    if (sock != kInvalidSocket) close_native();
    st = St::closed;
    if (handshaking) {
        // The pending read/write belong to the proxy handshake, not the user.
        r_active = w_active = false;
        rcb = nullptr;
        wcb = nullptr;
        r_deferred.reset();
        w_deferred.reset();
        hs.reset();
    }
    if (connecting || connect_cb) connect_result = Error(Errc::aborted, "socket closed");
    if (r_active) r_deferred = Error(Errc::aborted, "socket closed");
    if (w_active) w_deferred = Error(Errc::aborted, "socket closed");
    core.schedule(*this);
}

void TcpImpl::owner_gone() {
    owner_alive = false;
    // Move callbacks out first: destroying them may run arbitrary destructors.
    auto c = std::move(connect_cb);
    auto r = std::move(rcb);
    auto w = std::move(wcb);
    connect_cb = nullptr;
    rcb = nullptr;
    wcb = nullptr;
    r_active = w_active = false;
    connect_result.reset();
    r_deferred.reset();
    w_deferred.reset();
    close();
}

void TcpImpl::on_scheduled() {
    if (connect_result) {
        Error e = std::move(*connect_result);
        connect_result.reset();
        auto cb = std::move(connect_cb);
        connect_cb = nullptr;
        if (cb || owner_alive) {
            if (!e) {
                Counters::add(core.ctr.tcp_connect_ok);
            } else {
                Counters::add(core.ctr.tcp_connect_fail);
                Counters::add(core.ctr.tcp_connect_fail_by[errc_index(e.code)]);
            }
        }
        if (cb) cb(std::move(e));
    }
    if (w_active && w_deferred) {
        Error e = std::move(*w_deferred);
        w_deferred.reset();
        complete_write(std::move(e));
    }
    if (r_active && r_deferred) {
        Error e = std::move(*r_deferred);
        r_deferred.reset();
        complete_read(std::move(e), 0);
    }
    if (st == St::connecting || st == St::connected || st == St::handshaking) platform_progress();
}

TcpImpl::~TcpImpl() {
    if (sock != kInvalidSocket) {
        close_socket(sock);
        sock = kInvalidSocket;
        if (counted) Counters::sub(core.ctr.tcp_open);
    }
}

// ---------------------------------------------------------------------------
// ListenerImpl common

void ListenerImpl::accept(TcpListener::AcceptHandler cb) {
    if (a_active) {
        auto self = std::static_pointer_cast<ListenerImpl>(shared_from_this());
        core.post([self, cb = std::move(cb)] {
            if (self->owner_alive && cb) cb(Error(Errc::invalid_argument, "an accept is already pending"), nullptr);
        });
        return;
    }
    a_active = true;
    acb = std::move(cb);
    if (closed || sock == kInvalidSocket) {
        a_deferred = Error(closed ? Errc::aborted : Errc::invalid_argument,
                           closed ? "listener closed" : "listener is not listening");
        core.schedule(*this);
        return;
    }
#ifdef _WIN32
    if (!accept_op.in_flight()) issue_accept();
#else
    core.schedule(*this);
#endif
}

void ListenerImpl::deliver(Error e, socket_t s) {
    a_active = false;
    auto cb = std::move(acb);
    acb = nullptr;
    std::unique_ptr<TcpSocket> sock_obj;
    if (!e) {
        auto impl = std::make_shared<TcpImpl>(core);
        if (Error ae = impl->adopt(s)) {
            e = std::move(ae);
            Counters::add(core.ctr.tcp_accept_errors);
        } else {
            Counters::add(core.ctr.tcp_accepted);
            sock_obj = TcpAccess::make(core.owner, std::move(impl));
        }
    } else if (e.code != Errc::aborted) {
        Counters::add(core.ctr.tcp_accept_errors);
    }
    if (cb) cb(std::move(e), std::move(sock_obj));
    // If nobody took the socket it is closed by ~TcpSocket.
}

void ListenerImpl::close() {
    if (closed) return;
    closed = true;
    if (sock != kInvalidSocket) {
#ifdef __linux__
        core.del_fd(sock);
        core.retire(*this);
#endif
        close_socket(sock);
        sock = kInvalidSocket;
        Counters::sub(core.ctr.listeners_open);
    }
    if (a_active) {
        a_deferred = Error(Errc::aborted, "listener closed");
        core.schedule(*this);
    }
}

void ListenerImpl::owner_gone() {
    owner_alive = false;
    auto cb = std::move(acb);
    acb = nullptr;
    a_active = false;
    a_deferred.reset();
    close();
}

void ListenerImpl::on_scheduled() {
    if (a_active && a_deferred) {
        Error e = std::move(*a_deferred);
        a_deferred.reset();
        deliver(std::move(e), kInvalidSocket);
        return;
    }
#ifdef __linux__
    try_accept();
#endif
}

ListenerImpl::~ListenerImpl() {
    if (sock != kInvalidSocket) {
        close_socket(sock);
        Counters::sub(core.ctr.listeners_open);
    }
#ifdef _WIN32
    if (accept_sock != kInvalidSocket) close_socket(accept_sock);
#endif
}

}  // namespace detail
}  // namespace mn::net
