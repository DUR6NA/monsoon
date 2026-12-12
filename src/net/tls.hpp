// Blocking sockets with deadlines, and TLS over them, for worker threads
// (HttpClient uses both; other modules may reuse them).
//
// TLS uses the operating system: SChannel (SSPI) on Windows, and on Linux the
// system OpenSSL (libssl.so.3, falling back to libssl.so.1.1) loaded at
// runtime with dlopen — there is no OpenSSL build or link dependency. When no
// usable library is found, TLS operations fail with Errc::unsupported.
//
// Thread-safety: a BlockingSocket/TlsStream is used by one thread at a time,
// except interrupt(), which may be called from any thread while another
// thread is blocked in a call (but not concurrently with close/destruction).
#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

#include "base/endpoint.hpp"
#include "base/error.hpp"
#include "base/types.hpp"

namespace mn::net {

class BlockingSocket {
public:
    BlockingSocket();
    ~BlockingSocket();
    BlockingSocket(BlockingSocket&& o) noexcept;
    BlockingSocket& operator=(BlockingSocket&& o) noexcept;
    BlockingSocket(const BlockingSocket&) = delete;
    BlockingSocket& operator=(const BlockingSocket&) = delete;

    Error connect(const Endpoint& to, TimePoint deadline, const std::optional<IpAddress>& bind_address = std::nullopt,
                  std::string_view bind_interface = {});
    Error write_all(ByteSpan data, TimePoint deadline);
    // Reads at least one byte; Errc::eof on orderly close, Errc::timed_out at
    // the deadline, Errc::aborted after interrupt().
    Error read_some(MutByteSpan buf, size_t& n, TimePoint deadline);
    Error read_exact(MutByteSpan buf, TimePoint deadline);
    Error wait_readable(TimePoint deadline) { return wait(false, deadline); }
    Error wait_writable(TimePoint deadline) { return wait(true, deadline); }

    // Makes blocked and future calls fail promptly with Errc::aborted.
    void interrupt();
    bool interrupted() const { return interrupted_.load(std::memory_order_acquire); }
    void close();
    bool is_open() const;
    // True if an idle connection is unusable (peer closed it or sent
    // unexpected bytes). Non-blocking.
    bool is_stale() const;
    std::optional<Endpoint> local_endpoint() const;
    std::optional<Endpoint> remote_endpoint() const;
    std::intptr_t native_handle() const { return s_; }

private:
    Error wait(bool for_write, TimePoint deadline);
    std::intptr_t s_;
    std::atomic<bool> interrupted_{false};
};

class TlsStream {
public:
    // Whether TLS can be used at all; `why` explains when it cannot.
    static bool available(std::string* why = nullptr);

    explicit TlsStream(BlockingSocket sock);
    ~TlsStream();
    TlsStream(const TlsStream&) = delete;
    TlsStream& operator=(const TlsStream&) = delete;

    // Client handshake with SNI (omitted for IP literals). With `verify` the
    // certificate chain is validated against the system trust store and the
    // host name (or IP) is checked. TLS 1.2 minimum.
    Error handshake(std::string_view host, bool verify, TimePoint deadline);
    Error write_all(ByteSpan data, TimePoint deadline);
    // Errc::eof on close_notify or TCP close.
    Error read_some(MutByteSpan buf, size_t& n, TimePoint deadline);
    // Sends close_notify (best effort, short timeout) and closes the socket.
    void close();
    // Negotiated protocol, e.g. "TLS 1.3" (empty before the handshake).
    std::string protocol() const;
    // Decrypted or received-but-undecrypted bytes are pending.
    bool has_buffered_data() const;

    BlockingSocket& socket() { return sock_; }

private:
    struct Impl;
    BlockingSocket sock_;
    std::unique_ptr<Impl> impl_;
};

}  // namespace mn::net
