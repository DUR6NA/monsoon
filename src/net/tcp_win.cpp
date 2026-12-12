// TCP on IOCP: ConnectEx / AcceptEx / WSASend, and zero-byte WSARecv for
// reads (the user buffer is only ever touched synchronously on the loop
// thread, so destroying a socket can never leave the kernel writing into a
// freed buffer).
#ifdef _WIN32

#include <algorithm>
#include <atomic>
#include <climits>

#include "net/detail/tcp_impl.hpp"

namespace mn::net::detail {

namespace {

template <class Fn>
Fn load_extension(socket_t s, GUID guid) {
    Fn fn = nullptr;
    DWORD bytes = 0;
    if (::WSAIoctl(s, SIO_GET_EXTENSION_FUNCTION_POINTER, &guid, sizeof(guid), &fn, sizeof(fn), &bytes, nullptr,
                   nullptr) != 0)
        return nullptr;
    return fn;
}

LPFN_CONNECTEX connectex_for(socket_t s, int af) {
    static std::atomic<LPFN_CONNECTEX> cache[2];
    auto& slot = cache[af == AF_INET6 ? 1 : 0];
    LPFN_CONNECTEX fn = slot.load(std::memory_order_acquire);
    if (!fn) {
        fn = load_extension<LPFN_CONNECTEX>(s, WSAID_CONNECTEX);
        if (fn) slot.store(fn, std::memory_order_release);
    }
    return fn;
}

LPFN_ACCEPTEX acceptex_for(socket_t s, int af) {
    static std::atomic<LPFN_ACCEPTEX> cache[2];
    auto& slot = cache[af == AF_INET6 ? 1 : 0];
    LPFN_ACCEPTEX fn = slot.load(std::memory_order_acquire);
    if (!fn) {
        fn = load_extension<LPFN_ACCEPTEX>(s, WSAID_ACCEPTEX);
        if (fn) slot.store(fn, std::memory_order_release);
    }
    return fn;
}

char g_zero_byte[1] = {0};

socket_t new_tcp_socket(int af) {
    return ::WSASocketW(af, SOCK_STREAM, IPPROTO_TCP, nullptr, 0, WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT);
}

}  // namespace

// ---------------------------------------------------------------------------
// TcpImpl

Error TcpImpl::start_connect(const Endpoint& ep) {
    const int af = af_of(ep);
    sock = new_tcp_socket(af);
    if (sock == INVALID_SOCKET) return socket_error(::WSAGetLastError(), "creating socket");
    counted = true;
    Counters::add(core.ctr.tcp_open);
    if (Error e = core.associate(sock)) return e;
    if (Error e = set_nonblocking(sock, true)) return e;
    apply_options();

    Endpoint local(af == AF_INET ? IpAddress::any_v4() : IpAddress::any_v6(), 0);
    if (opts.bind_address) local.addr = opts.bind_address->unmapped();
    sockaddr_storage ls;
    sock_len llen = to_sockaddr(local, ls);
    if (::bind(sock, reinterpret_cast<sockaddr*>(&ls), llen) != 0)
        return socket_error(::WSAGetLastError(), "binding to " + local.addr.to_string());
    if (!opts.bind_interface.empty())
        if (Error e = bind_to_interface(sock, af, opts.bind_interface)) return e;

    LPFN_CONNECTEX cx = connectex_for(sock, af);
    if (!cx) return Error(Errc::unsupported, "ConnectEx is not available");
    sockaddr_storage rs;
    sock_len rlen = to_sockaddr(ep, rs);
    core.op_issued(connect_op, *this);
    if (!cx(sock, reinterpret_cast<sockaddr*>(&rs), rlen, nullptr, 0, nullptr, connect_op.ov())) {
        int e = ::WSAGetLastError();
        if (e != ERROR_IO_PENDING) {
            core.op_failed(connect_op);
            return socket_error(e, "connecting to " + ep.to_string());
        }
    }
    return {};
}

Error TcpImpl::adopt(socket_t s) {
    sock = s;
    counted = true;
    Counters::add(core.ctr.tcp_open);
    if (Error e = core.associate(sock)) return e;
    if (Error e = set_nonblocking(sock, true)) return e;
    apply_options();
    st = St::connected;
    maybe_readable = false;
    return {};
}

void TcpImpl::close_native() {
    if (sock == INVALID_SOCKET) return;
    // Cancels outstanding overlapped ops; their completions arrive later and
    // are ignored (the ops keep this object alive until then).
    ::closesocket(sock);
    sock = INVALID_SOCKET;
    maybe_readable = false;
    if (counted) {
        counted = false;
        Counters::sub(core.ctr.tcp_open);
    }
}

void TcpImpl::issue_zero_read() {
    WSABUF b{0, g_zero_byte};
    DWORD flags = 0;
    core.op_issued(read_op, *this);
    if (::WSARecv(sock, &b, 1, nullptr, &flags, read_op.ov(), nullptr) == SOCKET_ERROR) {
        int e = ::WSAGetLastError();
        if (e != WSA_IO_PENDING) {
            core.op_failed(read_op);
            r_deferred = socket_error(e);
            core.schedule(*this);
        }
    }
}

void TcpImpl::try_read() {
    if (!r_active || r_deferred || read_op.in_flight() || sock == INVALID_SOCKET) return;
    const int len = static_cast<int>(std::min<size_t>(rbuf.size(), INT_MAX));
    int n = ::recv(sock, reinterpret_cast<char*>(rbuf.data()), len, 0);
    if (n > 0) {
        maybe_readable = n == len;
        complete_read({}, static_cast<size_t>(n));
        return;
    }
    if (n == 0) {
        maybe_readable = false;
        complete_read(Error(Errc::eof), 0);
        return;
    }
    int e = ::WSAGetLastError();
    if (e == WSAEWOULDBLOCK) {
        maybe_readable = false;
        issue_zero_read();
        return;
    }
    complete_read(socket_error(e), 0);
}

void TcpImpl::kick_read() {
    if (read_op.in_flight()) return;  // a pending zero-byte read will continue
    if (maybe_readable) core.schedule(*this);
    else issue_zero_read();
}

void TcpImpl::issue_write_chunk() {
    const size_t rem = wbuf.size() - wdone;
    WSABUF b{static_cast<ULONG>(std::min<size_t>(rem, size_t{1} << 30)),
             const_cast<CHAR*>(reinterpret_cast<const CHAR*>(wbuf.data() + wdone))};
    core.op_issued(write_op, *this);
    if (::WSASend(sock, &b, 1, nullptr, 0, write_op.ov(), nullptr) == SOCKET_ERROR) {
        int e = ::WSAGetLastError();
        if (e != WSA_IO_PENDING) {
            core.op_failed(write_op);
            w_deferred = socket_error(e);
            core.schedule(*this);
        }
    }
}

void TcpImpl::kick_write() {
    if (write_op.in_flight()) return;
    issue_write_chunk();
}

void TcpImpl::platform_progress() {
    if (r_active && !r_deferred && maybe_readable && !read_op.in_flight()) try_read();
}

void TcpImpl::on_complete(IocpOp& op, DWORD bytes, bool ok) {
    if (sock == INVALID_SOCKET || st == St::closed) return;  // orphaned by close()
    const int err = ok ? 0 : op_error(sock, op);
    if (&op == &connect_op) {
        if (st != St::connecting) return;
        int e = err;
        if (!e && ::setsockopt(sock, SOL_SOCKET, SO_UPDATE_CONNECT_CONTEXT, nullptr, 0) != 0) e = ::WSAGetLastError();
        std::string what = target_idx < targets.size() ? "connecting to " + targets[target_idx].to_string() : "";
        on_raw_connect_done(e ? socket_error(e, std::move(what)) : Error{});
        return;
    }
    if (&op == &read_op) {
        if (!r_active || r_deferred) return;
        if (err) {
            complete_read(socket_error(err), 0);
            return;
        }
        maybe_readable = true;
        try_read();
        return;
    }
    if (&op == &write_op) {
        if (!w_active || w_deferred) return;
        if (err) {
            complete_write(socket_error(err));
            return;
        }
        wdone += bytes;
        Counters::add(core.ctr.tcp_bytes_out, bytes);
        if (wdone >= wbuf.size()) {
            complete_write({});
        } else if (bytes == 0) {
            complete_write(Error(Errc::connection_aborted, "send made no progress"));
        } else {
            issue_write_chunk();
        }
    }
}

// ---------------------------------------------------------------------------
// ListenerImpl

Error ListenerImpl::listen(const Endpoint& at, int backlog) {
    if (sock != INVALID_SOCKET || closed) return Error(Errc::invalid_argument, "listener already in use");
    family = af_of(at);
    sock = new_tcp_socket(family);
    if (sock == INVALID_SOCKET) return socket_error(::WSAGetLastError(), "creating listen socket");
    Counters::add(core.ctr.listeners_open);
    auto fail = [&](Error e) {
        ::closesocket(sock);
        sock = INVALID_SOCKET;
        Counters::sub(core.ctr.listeners_open);
        return e;
    };
    // Exclusive: nobody else can bind the same port (port hijacking protection).
    if (Error e = set_int_option(sock, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, 1, "SO_EXCLUSIVEADDRUSE")) return fail(e);
    if (family == AF_INET6)
        if (Error e = set_int_option(sock, IPPROTO_IPV6, IPV6_V6ONLY, 1, "IPV6_V6ONLY")) return fail(e);
    if (Error e = core.associate(sock)) return fail(e);
    sockaddr_storage ss;
    sock_len len = to_sockaddr(Endpoint(at.addr.unmapped(), at.port), ss);
    if (::bind(sock, reinterpret_cast<sockaddr*>(&ss), len) != 0)
        return fail(socket_error(::WSAGetLastError(), "binding to " + at.to_string()));
    if (::listen(sock, backlog > 0 ? backlog : SOMAXCONN) != 0)
        return fail(socket_error(::WSAGetLastError(), "listen on " + at.to_string()));
    return {};
}

void ListenerImpl::issue_accept() {
    accept_sock = new_tcp_socket(family);
    if (accept_sock == INVALID_SOCKET) {
        a_deferred = socket_error(::WSAGetLastError(), "creating accept socket");
        core.schedule(*this);
        return;
    }
    LPFN_ACCEPTEX ax = acceptex_for(sock, family);
    if (!ax) {
        ::closesocket(accept_sock);
        accept_sock = INVALID_SOCKET;
        a_deferred = Error(Errc::unsupported, "AcceptEx is not available");
        core.schedule(*this);
        return;
    }
    constexpr DWORD kAddrLen = sizeof(sockaddr_storage) + 16;
    DWORD bytes = 0;
    core.op_issued(accept_op, *this);
    if (!ax(sock, accept_sock, addr_buf, 0, kAddrLen, kAddrLen, &bytes, accept_op.ov())) {
        int e = ::WSAGetLastError();
        if (e != ERROR_IO_PENDING) {
            core.op_failed(accept_op);
            ::closesocket(accept_sock);
            accept_sock = INVALID_SOCKET;
            a_deferred = socket_error(e, "AcceptEx");
            core.schedule(*this);
        }
    }
}

void ListenerImpl::on_complete(IocpOp& op, DWORD, bool ok) {
    socket_t as = accept_sock;
    accept_sock = INVALID_SOCKET;
    if (closed || sock == INVALID_SOCKET) {
        close_socket(as);
        return;
    }
    int err = ok ? 0 : op_error(sock, op);
    if (!err && ::setsockopt(as, SOL_SOCKET, SO_UPDATE_ACCEPT_CONTEXT, reinterpret_cast<const char*>(&sock),
                             sizeof(sock)) != 0)
        err = ::WSAGetLastError();
    if (err) {
        close_socket(as);
        if (err == WSAECONNRESET || err == WSAECONNABORTED || err == ERROR_NETNAME_DELETED) {
            // The client gave up before we accepted; keep waiting.
            if (a_active) issue_accept();
            return;
        }
        if (a_active) deliver(socket_error(err, "accept"), INVALID_SOCKET);
        return;
    }
    if (!a_active) {
        close_socket(as);
        return;
    }
    deliver({}, as);
}

}  // namespace mn::net::detail

#endif  // _WIN32
