// HTTP/1.1 client for trackers, web seeds, UPnP SOAP and fetching lists.
//
// Requests run on worker threads with blocking sockets and deadlines; the
// final callback is always invoked on the loop thread, never re-entrantly.
// request(), cancel() and set_proxy() are thread-safe. After cancel(id) the
// callback for `id` is not invoked. The client must be destroyed before its
// EventLoop (and not concurrently with the loop running callbacks); the
// destructor cancels everything and joins the workers.
//
// Supported: http and https (SChannel / system OpenSSL), Content-Length,
// chunked and close-delimited bodies, redirects (301/302/303/307/308),
// keep-alive connection reuse per host, SOCKS5 and HTTP CONNECT proxies.
// No content codings are requested or decoded (no Accept-Encoding header).
//
// HttpResponse::error is ok only for a complete 2xx response. A non-2xx
// response sets Errc::http_error but still carries status, headers and body.
#pragma once

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "base/endpoint.hpp"
#include "base/error.hpp"
#include "base/types.hpp"
#include "net/proxy.hpp"

namespace mn::net {

class EventLoop;

struct HttpRequest {
    std::string method = "GET";
    std::string url;
    std::vector<std::pair<std::string, std::string>> headers;
    std::string body;
    Millis timeout{20000};  // whole request, redirects included
    int max_redirects = 5;
    size_t max_body = 16u << 20;  // also applies to streamed bodies
    std::optional<IpAddress> bind_address;
    std::string user_agent;
    // Streaming: receives the body of a final 2xx response in chunks, on the
    // loop thread, in order, before the final callback; the body is then not
    // collected into HttpResponse::body. Return false to abort (the final
    // callback reports Errc::aborted). Non-2xx bodies are always collected.
    std::function<bool(ByteSpan)> on_body_chunk;
    // Streaming only: receives the status and headers of the final 2xx
    // response on the loop thread, before its first body chunk (so a consumer
    // can validate e.g. 206 / Content-Range before using any bytes). Return
    // false to abort: no chunks follow and the final callback reports
    // Errc::aborted.
    std::function<bool(int status, const std::vector<std::pair<std::string, std::string>>& headers)> on_stream_head;
    bool verify_tls = true;
    // Optional: restrict to one network interface (see ConnectOptions).
    std::string bind_interface;
};

struct HttpResponse {
    Error error;
    int status = 0;
    std::vector<std::pair<std::string, std::string>> headers;
    std::string body;
    std::string final_url;  // after redirects
    Millis elapsed{};
    // First header with this name (case-insensitive), or "".
    std::string header(std::string_view name) const;
};

class HttpClient {
public:
    using Callback = std::function<void(HttpResponse)>;

    explicit HttpClient(EventLoop& loop, size_t max_concurrent = 8);
    ~HttpClient();
    HttpClient(const HttpClient&) = delete;
    HttpClient& operator=(const HttpClient&) = delete;

    u64 request(HttpRequest req, Callback cb);
    void cancel(u64 id);
    // Applies to requests started afterwards. Pooled connections made through
    // a different proxy are not reused.
    void set_proxy(std::optional<ProxyConfig> proxy);

    struct Shared;  // internal

private:
    std::shared_ptr<Shared> s_;
};

}  // namespace mn::net
