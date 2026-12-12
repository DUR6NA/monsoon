// Error values. Monsoon modules do not throw across module boundaries; fallible
// operations return mn::Error (or report it through a callback).
#pragma once

#include <string>

namespace mn {

enum class Errc : int {
    ok = 0,
    // Generic
    aborted,            // operation cancelled (socket closed, object shut down)
    timed_out,
    invalid_argument,
    not_found,
    unsupported,
    too_large,
    protocol_error,     // peer/tracker/node sent something malformed
    eof,                // orderly close by remote
    would_block,
    // Network
    connection_refused,
    connection_reset,
    connection_aborted,
    host_unreachable,
    network_unreachable,
    network_down,
    address_in_use,
    address_not_available,
    dns_failure,
    tls_error,
    http_error,         // non-2xx response (status in detail)
    proxy_error,
    // Disk
    permission_denied,
    disk_full,
    file_not_found,
    io_error,
    // Torrent
    hash_mismatch,
    other,
};

const char* errc_name(Errc e);

struct Error {
    Errc code = Errc::ok;
    int sys = 0;          // native error (errno / WSA / Win32) when available
    std::string detail;   // human-readable context

    Error() = default;
    Error(Errc c) : code(c) {}  // NOLINT: implicit by design
    Error(Errc c, std::string d) : code(c), detail(std::move(d)) {}
    Error(Errc c, int s, std::string d) : code(c), sys(s), detail(std::move(d)) {}

    explicit operator bool() const { return code != Errc::ok; }
    bool operator==(Errc c) const { return code == c; }

    // "connection refused (WSA 10061): connecting to 1.2.3.4:5"
    std::string message() const;

    // Map a native socket/file error (errno on POSIX, WSA/Win32 code on Windows).
    static Error from_native(int native, std::string detail = {});
    // The calling thread's last native error (errno / WSAGetLastError / GetLastError).
    static int last_native();
};

}  // namespace mn
