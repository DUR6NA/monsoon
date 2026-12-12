// Proxy configuration and the SOCKS5 / HTTP CONNECT client handshakes.
//
// ProxyHandshake is sans-IO and shared by the async TcpSocket path and the
// blocking HttpClient path. It never over-reads: bytes_wanted() is always
// the minimum needed, so tunnelled application data is left in the socket.
#pragma once

#include <optional>
#include <string>

#include "base/endpoint.hpp"
#include "base/error.hpp"
#include "base/types.hpp"

namespace mn::net {

struct ProxyConfig {
    enum class Type : u8 { none, socks5, http_connect };
    Type type = Type::none;
    std::string host;  // IP literal or host name
    u16 port = 0;
    std::string user;
    std::string password;
    // Policy flags interpreted by the engine / HttpClient:
    bool proxy_peer_connections = true;  // route BitTorrent peer connections through the proxy
    bool proxy_hostname_lookups = true;  // let the proxy resolve host names (no local DNS leak)

    bool enabled() const { return type != Type::none && !host.empty() && port != 0; }
    // Identity used for connection pooling.
    std::string key() const;
};

const char* proxy_type_name(ProxyConfig::Type t);

class ProxyHandshake {
public:
    // Target is either an IP literal or a host name (sent to the proxy as-is).
    ProxyHandshake(const ProxyConfig& cfg, std::string target_host, u16 target_port);

    // Bytes to send now (may be empty).
    Bytes take_output();
    // Exact number of bytes to read next; 0 when done or failed.
    size_t bytes_wanted() const;
    // Feeds exactly bytes_wanted() bytes (fewer is allowed; the rest is wanted next).
    Error feed(ByteSpan data);
    bool done() const { return state_ == State::done; }
    bool failed() const { return state_ == State::failed; }
    // SOCKS5: the address the proxy bound for us (informational).
    std::optional<Endpoint> bound() const { return bound_; }

private:
    enum class State : u8 {
        socks_method,
        socks_auth,
        socks_reply_head,
        socks_reply_addr,
        http_response,
        done,
        failed
    };
    Error fail(Error e);
    void queue_socks_connect();

    ProxyConfig cfg_;
    std::string host_;
    u16 port_;
    State state_;
    Bytes out_;
    Bytes in_;          // accumulated bytes of the current message
    size_t need_ = 0;   // bytes still needed for the current message
    std::optional<Endpoint> bound_;
};

}  // namespace mn::net
