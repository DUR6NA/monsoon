#include "base/error.hpp"

#include <cerrno>
#include <cstring>

#ifdef _WIN32
#include <winsock2.h>
#include <windows.h>
#else
#include <errno.h>
#endif

namespace mn {

const char* errc_name(Errc e) {
    switch (e) {
        case Errc::ok: return "ok";
        case Errc::aborted: return "aborted";
        case Errc::timed_out: return "timed out";
        case Errc::invalid_argument: return "invalid argument";
        case Errc::not_found: return "not found";
        case Errc::unsupported: return "unsupported";
        case Errc::too_large: return "too large";
        case Errc::protocol_error: return "protocol error";
        case Errc::eof: return "connection closed";
        case Errc::would_block: return "would block";
        case Errc::connection_refused: return "connection refused";
        case Errc::connection_reset: return "connection reset";
        case Errc::connection_aborted: return "connection aborted";
        case Errc::host_unreachable: return "host unreachable";
        case Errc::network_unreachable: return "network unreachable";
        case Errc::network_down: return "network down";
        case Errc::address_in_use: return "address in use";
        case Errc::address_not_available: return "address not available";
        case Errc::dns_failure: return "name lookup failed";
        case Errc::tls_error: return "TLS error";
        case Errc::http_error: return "HTTP error";
        case Errc::proxy_error: return "proxy error";
        case Errc::permission_denied: return "permission denied";
        case Errc::disk_full: return "disk full";
        case Errc::file_not_found: return "file not found";
        case Errc::io_error: return "I/O error";
        case Errc::hash_mismatch: return "hash mismatch";
        case Errc::other: return "error";
    }
    return "error";
}

std::string Error::message() const {
    std::string s = errc_name(code);
    if (sys != 0) {
        s += " (";
#ifdef _WIN32
        s += "code ";
#else
        s += "errno ";
#endif
        s += std::to_string(sys);
        s += ")";
    }
    if (!detail.empty()) {
        s += ": ";
        s += detail;
    }
    return s;
}

int Error::last_native() {
#ifdef _WIN32
    int w = WSAGetLastError();
    return w != 0 ? w : static_cast<int>(GetLastError());
#else
    return errno;
#endif
}

Error Error::from_native(int n, std::string detail) {
    Errc c = Errc::other;
#ifdef _WIN32
    switch (n) {
        case 0: c = Errc::ok; break;
        case WSAETIMEDOUT: case ERROR_SEM_TIMEOUT: case WAIT_TIMEOUT: c = Errc::timed_out; break;
        case WSAECONNREFUSED: case ERROR_CONNECTION_REFUSED: c = Errc::connection_refused; break;
        case WSAECONNRESET: case ERROR_NETNAME_DELETED: c = Errc::connection_reset; break;
        case WSAECONNABORTED: case ERROR_CONNECTION_ABORTED: c = Errc::connection_aborted; break;
        case WSAEHOSTUNREACH: case ERROR_HOST_UNREACHABLE: c = Errc::host_unreachable; break;
        case WSAENETUNREACH: case ERROR_NETWORK_UNREACHABLE: c = Errc::network_unreachable; break;
        case WSAENETDOWN: c = Errc::network_down; break;
        case WSAEADDRINUSE: c = Errc::address_in_use; break;
        case WSAEADDRNOTAVAIL: c = Errc::address_not_available; break;
        case WSAEWOULDBLOCK: c = Errc::would_block; break;
        case WSAEINVAL: case ERROR_INVALID_PARAMETER: c = Errc::invalid_argument; break;
        case ERROR_OPERATION_ABORTED: c = Errc::aborted; break;  // == WSA_OPERATION_ABORTED
        case WSAEACCES: case ERROR_ACCESS_DENIED: case ERROR_SHARING_VIOLATION: case ERROR_LOCK_VIOLATION:
            c = Errc::permission_denied; break;
        case ERROR_DISK_FULL: case ERROR_HANDLE_DISK_FULL: c = Errc::disk_full; break;
        case ERROR_FILE_NOT_FOUND: case ERROR_PATH_NOT_FOUND: c = Errc::file_not_found; break;
        case WSAHOST_NOT_FOUND: case WSANO_DATA: case WSATRY_AGAIN: c = Errc::dns_failure; break;
        default: c = Errc::other; break;
    }
#else
    switch (n) {
        case 0: c = Errc::ok; break;
        case ETIMEDOUT: c = Errc::timed_out; break;
        case ECONNREFUSED: c = Errc::connection_refused; break;
        case ECONNRESET: case EPIPE: c = Errc::connection_reset; break;
        case ECONNABORTED: c = Errc::connection_aborted; break;
        case EHOSTUNREACH: c = Errc::host_unreachable; break;
        case ENETUNREACH: c = Errc::network_unreachable; break;
        case ENETDOWN: c = Errc::network_down; break;
        case EADDRINUSE: c = Errc::address_in_use; break;
        case EADDRNOTAVAIL: c = Errc::address_not_available; break;
        case EAGAIN: c = Errc::would_block; break;
        case EINVAL: c = Errc::invalid_argument; break;
        case ECANCELED: c = Errc::aborted; break;
        case EACCES: case EPERM: case EROFS: c = Errc::permission_denied; break;
        case ENOSPC: case EDQUOT: c = Errc::disk_full; break;
        case ENOENT: c = Errc::file_not_found; break;
        case EIO: c = Errc::io_error; break;
        default: c = Errc::other; break;
    }
#endif
    Error e(c, n, std::move(detail));
    if (c == Errc::ok) e.sys = 0;
    return e;
}

}  // namespace mn
