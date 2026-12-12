#include <algorithm>
#include <climits>

#include "net/detail/platform.hpp"
#include "net/tls.hpp"

namespace mn::net {

using detail::kInvalidSocket;
using detail::socket_t;

namespace {
constexpr auto kSlice = std::chrono::milliseconds(100);  // cancellation latency bound

inline socket_t S(std::intptr_t v) { return static_cast<socket_t>(v); }
inline std::intptr_t I(socket_t s) { return static_cast<std::intptr_t>(s); }

bool would_block(int e) {
#ifdef _WIN32
    return e == WSAEWOULDBLOCK;
#else
    return e == EAGAIN || e == EWOULDBLOCK;
#endif
}
}  // namespace

BlockingSocket::BlockingSocket() : s_(I(kInvalidSocket)) {}
BlockingSocket::~BlockingSocket() { close(); }
BlockingSocket::BlockingSocket(BlockingSocket&& o) noexcept : s_(o.s_) {
    interrupted_.store(o.interrupted_.load());
    o.s_ = I(kInvalidSocket);
}
BlockingSocket& BlockingSocket::operator=(BlockingSocket&& o) noexcept {
    if (this != &o) {
        close();
        s_ = o.s_;
        interrupted_.store(o.interrupted_.load());
        o.s_ = I(kInvalidSocket);
    }
    return *this;
}

bool BlockingSocket::is_open() const { return S(s_) != kInvalidSocket; }

void BlockingSocket::close() {
    if (S(s_) != kInvalidSocket) {
        detail::close_socket(S(s_));
        s_ = I(kInvalidSocket);
    }
}

void BlockingSocket::interrupt() {
    interrupted_.store(true, std::memory_order_release);
    if (S(s_) != kInvalidSocket) {
#ifdef _WIN32
        ::shutdown(S(s_), SD_BOTH);
#else
        ::shutdown(S(s_), SHUT_RDWR);
#endif
    }
}

std::optional<Endpoint> BlockingSocket::local_endpoint() const { return detail::local_endpoint_of(S(s_)); }
std::optional<Endpoint> BlockingSocket::remote_endpoint() const { return detail::remote_endpoint_of(S(s_)); }

Error BlockingSocket::wait(bool for_write, TimePoint deadline) {
    const socket_t s = S(s_);
    if (s == kInvalidSocket) return Error(Errc::invalid_argument, "socket not open");
    for (;;) {
        if (interrupted()) return Error(Errc::aborted, "cancelled");
        auto now = Clock::now();
        if (now >= deadline) return Error(Errc::timed_out, "timed out");
        auto slice = std::min<Duration>(deadline - now, kSlice);
        auto us = std::max<i64>(1, std::chrono::duration_cast<Micros>(slice).count());
#ifdef _WIN32
        fd_set rf, wf, ef;
        FD_ZERO(&rf);
        FD_ZERO(&wf);
        FD_ZERO(&ef);
        FD_SET(s, for_write ? &wf : &rf);
        FD_SET(s, &ef);  // reports failed non-blocking connects
        timeval tv;
        tv.tv_sec = static_cast<long>(us / 1000000);
        tv.tv_usec = static_cast<long>(us % 1000000);
        int r = ::select(0, &rf, &wf, &ef, &tv);
        if (r > 0) return {};
        if (r < 0) return detail::socket_error(::WSAGetLastError(), "select");
#else
        pollfd p{};
        p.fd = s;
        p.events = static_cast<short>(for_write ? POLLOUT : POLLIN);
        int ms = static_cast<int>((us + 999) / 1000);
        int r = ::poll(&p, 1, ms);
        if (r > 0) return {};
        if (r < 0 && errno != EINTR) return detail::socket_error(errno, "poll");
#endif
    }
}

Error BlockingSocket::connect(const Endpoint& to_in, TimePoint deadline, const std::optional<IpAddress>& bind_address,
                              std::string_view bind_interface) {
    detail::ensure_net_init();
    close();
    const Endpoint to(to_in.addr.unmapped(), to_in.port);
    const int af = detail::af_of(to);
#ifdef _WIN32
    socket_t s = ::WSASocketW(af, SOCK_STREAM, IPPROTO_TCP, nullptr, 0, WSA_FLAG_NO_HANDLE_INHERIT);
    if (s == INVALID_SOCKET) return detail::socket_error(::WSAGetLastError(), "creating socket");
#else
    socket_t s = ::socket(af, SOCK_STREAM | SOCK_CLOEXEC, IPPROTO_TCP);
    if (s < 0) return detail::socket_error(errno, "creating socket");
#endif
    s_ = I(s);
    auto fail = [&](Error e) {
        close();
        return e;
    };
    if (Error e = detail::set_nonblocking(s, true)) return fail(e);
    (void)detail::set_int_option(s, IPPROTO_TCP, TCP_NODELAY, 1, "TCP_NODELAY");
    if (!bind_interface.empty())
        if (Error e = detail::bind_to_interface(s, af, bind_interface)) return fail(e);
    if (bind_address) {
        IpAddress b = bind_address->unmapped();
        if (b.is_v4() != to.is_v4())
            return fail(Error(Errc::address_not_available, "bind address family does not match " + to.to_string()));
        sockaddr_storage ls;
        auto llen = detail::to_sockaddr(Endpoint(b, 0), ls);
        if (::bind(s, reinterpret_cast<sockaddr*>(&ls), llen) != 0)
            return fail(detail::socket_error(detail::last_socket_error(), "binding to " + b.to_string()));
    }
    sockaddr_storage rs;
    auto rlen = detail::to_sockaddr(to, rs);
    int r = ::connect(s, reinterpret_cast<sockaddr*>(&rs), rlen);
    if (r != 0) {
        int e = detail::last_socket_error();
#ifdef _WIN32
        bool pending = e == WSAEWOULDBLOCK;
#else
        bool pending = e == EINPROGRESS || e == EINTR;
#endif
        if (!pending) return fail(detail::socket_error(e, "connecting to " + to.to_string()));
        if (Error we = wait(true, deadline)) {
            if (we.code == Errc::timed_out) we.detail = "connecting to " + to.to_string() + " timed out";
            return fail(we);
        }
        int soerr = 0;
        detail::sock_len len = sizeof(soerr);
        if (::getsockopt(s, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&soerr), &len) != 0)
            soerr = detail::last_socket_error();
        if (soerr != 0) return fail(detail::socket_error(soerr, "connecting to " + to.to_string()));
    }
    return {};
}

Error BlockingSocket::write_all(ByteSpan data, TimePoint deadline) {
    const socket_t s = S(s_);
    if (s == kInvalidSocket) return Error(Errc::invalid_argument, "socket not open");
    size_t off = 0;
    while (off < data.size()) {
        if (interrupted()) return Error(Errc::aborted, "cancelled");
        size_t chunk = std::min<size_t>(data.size() - off, INT_MAX);
#ifdef _WIN32
        int n = ::send(s, reinterpret_cast<const char*>(data.data() + off), static_cast<int>(chunk), 0);
#else
        ssize_t n = ::send(s, data.data() + off, chunk, MSG_NOSIGNAL);
#endif
        if (n >= 0) {
            off += static_cast<size_t>(n);
            continue;
        }
        int e = detail::last_socket_error();
#ifndef _WIN32
        if (e == EINTR) continue;
#endif
        if (!would_block(e)) return detail::socket_error(e, "send");
        if (Error we = wait(true, deadline)) return we;
    }
    return {};
}

Error BlockingSocket::read_some(MutByteSpan buf, size_t& n, TimePoint deadline) {
    n = 0;
    const socket_t s = S(s_);
    if (s == kInvalidSocket) return Error(Errc::invalid_argument, "socket not open");
    if (buf.empty()) return Error(Errc::invalid_argument, "empty buffer");
    for (;;) {
        if (interrupted()) return Error(Errc::aborted, "cancelled");
        size_t want = std::min<size_t>(buf.size(), INT_MAX);
#ifdef _WIN32
        int r = ::recv(s, reinterpret_cast<char*>(buf.data()), static_cast<int>(want), 0);
#else
        ssize_t r = ::recv(s, buf.data(), want, 0);
#endif
        if (r > 0) {
            n = static_cast<size_t>(r);
            return {};
        }
        if (r == 0) return interrupted() ? Error(Errc::aborted, "cancelled") : Error(Errc::eof);
        int e = detail::last_socket_error();
#ifndef _WIN32
        if (e == EINTR) continue;
#endif
        if (!would_block(e)) return detail::socket_error(e, "recv");
        if (Error we = wait(false, deadline)) return we;
    }
}

Error BlockingSocket::read_exact(MutByteSpan buf, TimePoint deadline) {
    size_t got = 0;
    while (got < buf.size()) {
        size_t n = 0;
        if (Error e = read_some(buf.subspan(got), n, deadline)) return e;
        got += n;
    }
    return {};
}

bool BlockingSocket::is_stale() const {
    const socket_t s = S(s_);
    if (s == kInvalidSocket) return true;
#ifdef _WIN32
    fd_set rf, ef;
    FD_ZERO(&rf);
    FD_ZERO(&ef);
    FD_SET(s, &rf);
    FD_SET(s, &ef);
    timeval tv{0, 0};
    int r = ::select(0, &rf, nullptr, &ef, &tv);
    return r != 0;  // readable (EOF/data), error, or select failure
#else
    pollfd p{};
    p.fd = s;
    p.events = POLLIN;
    int r = ::poll(&p, 1, 0);
    return r != 0;
#endif
}

}  // namespace mn::net
