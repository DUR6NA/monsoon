// TCP on epoll (edge-triggered, non-blocking sockets). Reads and writes are
// attempted from the loop's ready queue or on readiness events, never inside
// the user's call, so callbacks are never re-entrant.
#ifdef __linux__

#include <sys/epoll.h>

#include <algorithm>

#include "net/detail/tcp_impl.hpp"

namespace mn::net::detail {

namespace {
constexpr u32 kSockEvents = EPOLLIN | EPOLLOUT | EPOLLRDHUP | EPOLLET;
}

Error TcpImpl::start_connect(const Endpoint& ep) {
    const int af = af_of(ep);
    sock = ::socket(af, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, IPPROTO_TCP);
    if (sock < 0) {
        sock = kInvalidSocket;
        return socket_error(errno, "creating socket");
    }
    counted = true;
    Counters::add(core.ctr.tcp_open);
    apply_options();
    if (!opts.bind_interface.empty())
        if (Error e = bind_to_interface(sock, af, opts.bind_interface)) return e;
    if (opts.bind_address) {
        sockaddr_storage ls;
        sock_len llen = to_sockaddr(Endpoint(opts.bind_address->unmapped(), 0), ls);
        if (::bind(sock, reinterpret_cast<sockaddr*>(&ls), llen) != 0)
            return socket_error(errno, "binding to " + opts.bind_address->to_string());
    }
    if (Error e = core.add_fd(sock, *this, kSockEvents)) return e;
    registered = true;
    readable = writable = hup = false;
    sockaddr_storage rs;
    sock_len rlen = to_sockaddr(ep, rs);
    int r;
    do {
        r = ::connect(sock, reinterpret_cast<sockaddr*>(&rs), rlen);
    } while (r != 0 && errno == EINTR);
    if (r == 0) {
        // Connected immediately (typical on loopback): finish from the ready queue.
        raw_connecting = false;
        writable = true;
        raw_connect_result = Error{};
        core.schedule(*this);
        return {};
    }
    if (errno != EINPROGRESS) return socket_error(errno, "connecting to " + ep.to_string());
    raw_connecting = true;
    return {};
}

Error TcpImpl::adopt(socket_t s) {
    sock = s;
    counted = true;
    Counters::add(core.ctr.tcp_open);
    apply_options();
    if (Error e = core.add_fd(sock, *this, kSockEvents)) return e;
    registered = true;
    // Data may have arrived before registration; probe once.
    readable = writable = true;
    hup = false;
    st = St::connected;
    return {};
}

void TcpImpl::close_native() {
    if (sock == kInvalidSocket) return;
    if (registered) {
        core.del_fd(sock);
        registered = false;
        // The current epoll batch may still reference this object.
        core.retire(*this);
    }
    close_socket(sock);
    sock = kInvalidSocket;
    raw_connecting = false;
    raw_connect_result.reset();
    readable = writable = false;
    if (counted) {
        counted = false;
        Counters::sub(core.ctr.tcp_open);
    }
}

void TcpImpl::kick_read() { core.schedule(*this); }
void TcpImpl::kick_write() { core.schedule(*this); }

void TcpImpl::try_read() {
    while (r_active && !r_deferred && readable && sock != kInvalidSocket) {
        ssize_t n = ::recv(sock, rbuf.data(), rbuf.size(), 0);
        if (n > 0) {
            // A short read drained the socket buffer; the next edge will tell
            // us about more data. After a hang-up keep probing until EOF.
            if (static_cast<size_t>(n) < rbuf.size() && !hup) readable = false;
            complete_read({}, static_cast<size_t>(n));
            return;
        }
        if (n == 0) {
            complete_read(Error(Errc::eof), 0);
            return;
        }
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            readable = false;
            return;
        }
        complete_read(socket_error(errno), 0);
        return;
    }
}

void TcpImpl::try_write() {
    while (w_active && !w_deferred && writable && sock != kInvalidSocket) {
        const size_t rem = wbuf.size() - wdone;
        ssize_t n = ::send(sock, wbuf.data() + wdone, rem, MSG_NOSIGNAL);
        if (n >= 0) {
            wdone += static_cast<size_t>(n);
            Counters::add(core.ctr.tcp_bytes_out, static_cast<u64>(n));
            if (wdone >= wbuf.size()) {
                complete_write({});
                return;
            }
            if (static_cast<size_t>(n) < rem) writable = false;  // buffer full; wait for EPOLLOUT
            continue;
        }
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            writable = false;
            return;
        }
        complete_write(socket_error(errno));
        return;
    }
}

void TcpImpl::platform_progress() {
    if (raw_connect_result) {
        Error e = std::move(*raw_connect_result);
        raw_connect_result.reset();
        on_raw_connect_done(std::move(e));
        return;
    }
    if (st != St::connected && st != St::handshaking) return;
    try_write();
    if (st != St::connected && st != St::handshaking) return;
    try_read();
}

void TcpImpl::on_events(u32 ev) {
    if (sock == kInvalidSocket || st == St::closed) return;
    if (ev & (EPOLLRDHUP | EPOLLHUP | EPOLLERR)) hup = true;
    if (ev & (EPOLLIN | EPOLLRDHUP | EPOLLHUP | EPOLLERR)) readable = true;
    if (ev & (EPOLLOUT | EPOLLHUP | EPOLLERR)) writable = true;
    if (raw_connecting) {
        if (!(ev & (EPOLLOUT | EPOLLERR | EPOLLHUP))) return;
        raw_connecting = false;
        int err = 0;
        socklen_t len = sizeof(err);
        if (::getsockopt(sock, SOL_SOCKET, SO_ERROR, &err, &len) != 0) err = errno;
        if (!err && (ev & (EPOLLERR | EPOLLHUP)) && !(ev & EPOLLOUT)) err = ECONNREFUSED;
        std::string what = target_idx < targets.size() ? "connecting to " + targets[target_idx].to_string() : "";
        if (err) hup = false;
        on_raw_connect_done(err ? socket_error(err, std::move(what)) : Error{});
        return;
    }
    if (st != St::connected && st != St::handshaking) return;
    try_write();
    if (sock == kInvalidSocket || (st != St::connected && st != St::handshaking)) return;
    try_read();
}

// ---------------------------------------------------------------------------
// ListenerImpl

Error ListenerImpl::listen(const Endpoint& at, int backlog) {
    if (sock != kInvalidSocket || closed) return Error(Errc::invalid_argument, "listener already in use");
    family = af_of(at);
    sock = ::socket(family, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, IPPROTO_TCP);
    if (sock < 0) {
        sock = kInvalidSocket;
        return socket_error(errno, "creating listen socket");
    }
    Counters::add(core.ctr.listeners_open);
    auto fail = [&](Error e) {
        close_socket(sock);
        sock = kInvalidSocket;
        Counters::sub(core.ctr.listeners_open);
        return e;
    };
    // On Linux SO_REUSEADDR only allows rebinding over TIME_WAIT; it never
    // lets two sockets listen on the same port.
    if (Error e = set_int_option(sock, SOL_SOCKET, SO_REUSEADDR, 1, "SO_REUSEADDR")) return fail(e);
    if (family == AF_INET6)
        if (Error e = set_int_option(sock, IPPROTO_IPV6, IPV6_V6ONLY, 1, "IPV6_V6ONLY")) return fail(e);
    sockaddr_storage ss;
    sock_len len = to_sockaddr(Endpoint(at.addr.unmapped(), at.port), ss);
    if (::bind(sock, reinterpret_cast<sockaddr*>(&ss), len) != 0)
        return fail(socket_error(errno, "binding to " + at.to_string()));
    if (::listen(sock, backlog > 0 ? backlog : SOMAXCONN) != 0)
        return fail(socket_error(errno, "listen on " + at.to_string()));
    if (Error e = core.add_fd(sock, *this, EPOLLIN | EPOLLET)) return fail(e);
    readable = true;
    return {};
}

void ListenerImpl::try_accept() {
    while (a_active && !a_deferred && readable && !closed && sock != kInvalidSocket) {
        int fd = ::accept4(sock, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (fd >= 0) {
            deliver({}, fd);
            return;
        }
        int e = errno;
        if (e == EAGAIN || e == EWOULDBLOCK) {
            readable = false;
            return;
        }
        // Errors that concern only the pending connection: skip it.
        if (e == EINTR || e == ECONNABORTED || e == EPROTO || e == ENETDOWN || e == ENOPROTOOPT ||
            e == EHOSTDOWN || e == ENONET || e == EHOSTUNREACH || e == EOPNOTSUPP || e == ENETUNREACH ||
            e == EPERM)
            continue;
        deliver(socket_error(e, "accept"), kInvalidSocket);
        return;
    }
}

void ListenerImpl::on_events(u32) {
    if (closed) return;
    readable = true;
    try_accept();
}

}  // namespace mn::net::detail

#endif  // __linux__
