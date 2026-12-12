#include "net/proxy.hpp"

#include <cstring>

#include "base/byte_io.hpp"
#include "base/encoding.hpp"
#include "base/strings.hpp"

namespace mn::net {

const char* proxy_type_name(ProxyConfig::Type t) {
    switch (t) {
        case ProxyConfig::Type::none: return "none";
        case ProxyConfig::Type::socks5: return "SOCKS5";
        case ProxyConfig::Type::http_connect: return "HTTP CONNECT";
    }
    return "?";
}

std::string ProxyConfig::key() const {
    if (!enabled()) return {};
    return std::string(proxy_type_name(type)) + "|" + to_lower(host) + "|" + std::to_string(port) + "|" + user + "|" +
           std::to_string(std::hash<std::string>{}(password));
}

namespace {
constexpr size_t kMaxHttpResponse = 16 * 1024;

bool has_ctl(std::string_view s) {
    for (char c : s)
        if (static_cast<unsigned char>(c) < 0x20 || c == 0x7f) return true;
    return false;
}

const char* socks_reply_text(u8 rep) {
    switch (rep) {
        case 1: return "general SOCKS server failure";
        case 2: return "connection not allowed by proxy ruleset";
        case 3: return "network unreachable (reported by proxy)";
        case 4: return "host unreachable (reported by proxy)";
        case 5: return "connection refused (reported by proxy)";
        case 6: return "TTL expired (reported by proxy)";
        case 7: return "command not supported by proxy";
        case 8: return "address type not supported by proxy";
        default: return "unknown SOCKS5 error";
    }
}

Errc socks_reply_errc(u8 rep) {
    switch (rep) {
        case 3: return Errc::network_unreachable;
        case 4: return Errc::host_unreachable;
        case 5: return Errc::connection_refused;
        case 6: return Errc::timed_out;
        default: return Errc::proxy_error;
    }
}
}  // namespace

ProxyHandshake::ProxyHandshake(const ProxyConfig& cfg, std::string target_host, u16 target_port)
    : cfg_(cfg), host_(std::move(target_host)), port_(target_port), state_(State::failed) {
    if (host_.size() >= 2 && host_.front() == '[' && host_.back() == ']') host_ = host_.substr(1, host_.size() - 2);
    if (host_.empty() || has_ctl(host_)) {
        state_ = State::failed;
        return;
    }
    if (cfg_.type == ProxyConfig::Type::socks5) {
        bool auth = !cfg_.user.empty() || !cfg_.password.empty();
        out_ = {5, static_cast<u8>(auth ? 2 : 1), 0x00};
        if (auth) out_.push_back(0x02);
        state_ = State::socks_method;
        need_ = 2;
    } else if (cfg_.type == ProxyConfig::Type::http_connect) {
        auto ip = IpAddress::parse(host_);
        std::string hp = (ip && ip->is_v6() ? "[" + host_ + "]" : host_) + ":" + std::to_string(port_);
        std::string req = "CONNECT " + hp + " HTTP/1.1\r\nHost: " + hp + "\r\n";
        if (!cfg_.user.empty() || !cfg_.password.empty()) {
            req += "Proxy-Authorization: Basic " + base64_encode(as_bytes(cfg_.user + ":" + cfg_.password)) + "\r\n";
        }
        req += "\r\n";
        out_ = to_bytes(req);
        state_ = State::http_response;
        need_ = 4;
    }
}

Error ProxyHandshake::fail(Error e) {
    state_ = State::failed;
    out_.clear();
    need_ = 0;
    return e;
}

Bytes ProxyHandshake::take_output() {
    Bytes o;
    o.swap(out_);
    return o;
}

size_t ProxyHandshake::bytes_wanted() const {
    if (state_ == State::done || state_ == State::failed) return 0;
    return need_;
}

void ProxyHandshake::queue_socks_connect() {
    out_ = {5, 1, 0};
    if (auto ip = IpAddress::parse(host_)) {
        IpAddress a = ip->unmapped();
        out_.push_back(a.is_v4() ? 1 : 4);
        auto s = a.span();
        out_.insert(out_.end(), s.begin(), s.end());
    } else {
        out_.push_back(3);
        out_.push_back(static_cast<u8>(host_.size()));
        out_.insert(out_.end(), host_.begin(), host_.end());
    }
    out_.push_back(static_cast<u8>(port_ >> 8));
    out_.push_back(static_cast<u8>(port_));
    state_ = State::socks_reply_head;
    in_.clear();
    need_ = 2;
}

Error ProxyHandshake::feed(ByteSpan data) {
    if (state_ == State::failed) return Error(Errc::proxy_error, "invalid proxy handshake target");
    if (state_ == State::done) return {};
    if (data.size() > need_) return fail(Error(Errc::invalid_argument, "proxy handshake fed too many bytes"));
    in_.insert(in_.end(), data.begin(), data.end());
    need_ -= data.size();

    switch (state_) {
        case State::socks_method: {
            if (need_) return {};
            if (in_[0] != 5) return fail(Error(Errc::proxy_error, "proxy is not a SOCKS5 server"));
            u8 m = in_[1];
            in_.clear();
            if (m == 0x00) {
                queue_socks_connect();
                return {};
            }
            if (m == 0x02 && (!cfg_.user.empty() || !cfg_.password.empty())) {
                if (cfg_.user.size() > 255 || cfg_.password.size() > 255)
                    return fail(Error(Errc::invalid_argument, "SOCKS5 user name or password longer than 255 bytes"));
                out_ = {1, static_cast<u8>(cfg_.user.size())};
                out_.insert(out_.end(), cfg_.user.begin(), cfg_.user.end());
                out_.push_back(static_cast<u8>(cfg_.password.size()));
                out_.insert(out_.end(), cfg_.password.begin(), cfg_.password.end());
                state_ = State::socks_auth;
                need_ = 2;
                return {};
            }
            if (m == 0xFF)
                return fail(Error(Errc::proxy_error, cfg_.user.empty() ? "SOCKS5 proxy requires authentication"
                                                                       : "SOCKS5 proxy accepted no offered auth method"));
            return fail(Error(Errc::proxy_error, "SOCKS5 proxy chose an unsupported auth method"));
        }
        case State::socks_auth: {
            if (need_) return {};
            u8 status = in_[1];
            in_.clear();
            if (status != 0) return fail(Error(Errc::proxy_error, "SOCKS5 proxy rejected the user name or password"));
            queue_socks_connect();
            return {};
        }
        case State::socks_reply_head: {
            if (need_) return {};
            if (in_[0] != 5) return fail(Error(Errc::proxy_error, "malformed SOCKS5 reply"));
            u8 rep = in_[1];
            if (rep != 0) return fail(Error(socks_reply_errc(rep), socks_reply_text(rep)));
            state_ = State::socks_reply_addr;
            need_ = 3;  // RSV, ATYP, first address byte
            return {};
        }
        case State::socks_reply_addr: {
            if (need_) return {};
            if (in_.size() == 5) {
                u8 atyp = in_[3];
                if (atyp == 1) need_ = 3 + 2;
                else if (atyp == 4) need_ = 15 + 2;
                else if (atyp == 3) need_ = static_cast<size_t>(in_[4]) + 2;
                else return fail(Error(Errc::proxy_error, "malformed SOCKS5 reply address"));
                return {};
            }
            u8 atyp = in_[3];
            const u8* p = in_.data() + 4;
            if (atyp == 1) {
                bound_ = Endpoint(IpAddress::v4(p[0], p[1], p[2], p[3]), load_be16(p + 4));
            } else if (atyp == 4) {
                std::array<u8, 16> b{};
                std::memcpy(b.data(), p, 16);
                bound_ = Endpoint(IpAddress::v6(b), load_be16(p + 16));
            }
            in_.clear();
            state_ = State::done;
            return {};
        }
        case State::http_response: {
            if (in_.size() > kMaxHttpResponse) return fail(Error(Errc::proxy_error, "HTTP proxy response too large"));
            std::string_view s = as_string_view(in_);
            if (s.size() >= 4 && s.substr(s.size() - 4) == "\r\n\r\n") {
                auto eol = s.find("\r\n");
                std::string_view line = s.substr(0, eol);
                if (!starts_with(line, "HTTP/1.")) return fail(Error(Errc::proxy_error, "proxy is not an HTTP proxy"));
                auto sp = line.find(' ');
                int status = 0;
                if (sp != std::string_view::npos) {
                    auto v = parse_uint(line.substr(sp + 1, 3));
                    if (v && *v < 1000) status = static_cast<int>(*v);
                }
                if (status >= 200 && status < 300) {
                    in_.clear();
                    state_ = State::done;
                    return {};
                }
                if (status == 407) return fail(Error(Errc::proxy_error, "HTTP proxy requires authentication (407)"));
                return fail(Error(Errc::proxy_error, "HTTP proxy refused CONNECT: " + std::string(line.substr(0, 200))));
            }
            // Never read past the blank line: want just enough to complete "\r\n\r\n".
            if (ends_with(s, "\r\n\r")) need_ = 1;
            else if (ends_with(s, "\r\n")) need_ = 2;
            else if (ends_with(s, "\r")) need_ = 3;
            else need_ = 4;
            return {};
        }
        default: return {};
    }
}

}  // namespace mn::net
