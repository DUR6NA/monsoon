#include "tracker/http_tracker.hpp"

#include <cstdio>

#include "base/bencode.hpp"
#include "base/encoding.hpp"
#include "base/strings.hpp"
#include "tracker/tracker_url.hpp"

namespace mn::tracker {

namespace {

// Appends key=value pairs to a URL that may already carry a query string.
class QueryAppender {
public:
    explicit QueryAppender(std::string& url) : url_(url) {
        auto q = url_.find('?');
        if (q == std::string::npos) {
            first_sep_ = '?';
        } else if (url_.back() == '?' || url_.back() == '&') {
            first_sep_ = 0;
        } else {
            first_sep_ = '&';
        }
    }
    void add(std::string_view key, std::string_view value) {
        if (first_) {
            if (first_sep_) url_ += first_sep_;
            first_ = false;
        } else {
            url_ += '&';
        }
        url_ += key;
        url_ += '=';
        url_ += value;
    }
    void add(std::string_view key, u64 value) { add(key, std::to_string(value)); }

private:
    std::string& url_;
    char first_sep_ = '?';
    bool first_ = true;
};

std::string strip_fragment(std::string_view url) {
    std::string s(trim(url));
    if (auto h = s.find('#'); h != std::string::npos) s.resize(h);
    return s;
}

// Skips a UTF-8 BOM and whitespace some trackers put before the dictionary.
ByteSpan skip_leading_noise(ByteSpan body) {
    size_t i = 0;
    if (body.size() >= 3 && body[0] == 0xEF && body[1] == 0xBB && body[2] == 0xBF) i = 3;
    while (i < body.size() && (body[i] == ' ' || body[i] == '\r' || body[i] == '\n' || body[i] == '\t')) ++i;
    return body.subspan(i);
}

bool looks_like_html(ByteSpan body) {
    std::string_view s = as_string_view(body.subspan(0, body.size() < 512 ? body.size() : 512));
    return !s.empty() && s[0] == '<' &&
           (icontains(s, "<html") || icontains(s, "<!doctype") || icontains(s, "<head") || icontains(s, "<body"));
}

Error decode_dict(ByteSpan body, BValue& v, std::string_view what) {
    if (body.size() > kMaxTrackerResponse) return Error(Errc::too_large, std::string(what) + " too large");
    ByteSpan b = skip_leading_noise(body);
    if (b.empty()) return Error(Errc::protocol_error, std::string("empty ") + std::string(what));
    BDecodeOptions o;
    o.max_depth = 32;
    o.max_items = 400'000;
    o.allow_trailing = true;  // some trackers append a newline or junk
    std::string err;
    if (!bdecode(b, v, &err, nullptr, o)) {
        if (looks_like_html(b))
            return Error(Errc::protocol_error, "tracker sent a web page instead of a tracker response");
        return Error(Errc::protocol_error, std::string(what) + " is not valid bencoding (" + err + ")");
    }
    if (!v.is_dict()) return Error(Errc::protocol_error, std::string(what) + " is not a dictionary");
    return {};
}

i64 non_negative_or(const BValue& d, std::string_view key, i64 fallback) {
    auto v = d.get_int(key);
    if (!v || *v < 0) return fallback;
    return *v;
}

std::optional<IpAddress> ip_from_bytes(std::string_view s) {
    if (s.size() == 4) {
        auto b = as_bytes(s);
        return IpAddress::v4(b[0], b[1], b[2], b[3]);
    }
    if (s.size() == 16) {
        std::array<u8, 16> a{};
        for (size_t i = 0; i < 16; ++i) a[i] = static_cast<u8>(s[i]);
        return IpAddress::v6(a);
    }
    return std::nullopt;
}

bool looks_like_hostname(std::string_view s) {
    for (char c : s) {
        bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' ||
                  c == '-' || c == '_';
        if (!ok) return false;
    }
    return true;
}

void add_peer(std::vector<Endpoint>& out, const Endpoint& e) {
    if (out.size() >= kMaxPeersPerResponse) return;
    if (plausible_peer(e)) out.push_back(e);
}

void parse_peer_value(const BValue& v, IpAddress::Family compact_family, std::vector<Endpoint>& out) {
    if (v.is_string()) {
        size_t stride = compact_family == IpAddress::Family::v4 ? 6 : 18;
        ByteSpan data = v.as_bytes();
        size_t n = data.size() / stride;
        if (n > kMaxPeersPerResponse) n = kMaxPeersPerResponse;
        for (const auto& e : Endpoint::parse_compact_list(data.subspan(0, n * stride), compact_family))
            add_peer(out, e);
        return;
    }
    if (!v.is_list()) return;
    for (const auto& item : v.as_list()) {
        if (out.size() >= kMaxPeersPerResponse) break;
        if (!item.is_dict()) continue;
        const std::string* ip = item.get_string("ip");
        auto port = item.get_int("port");
        if (!ip || !port || *port <= 0 || *port > 65535) continue;
        std::optional<IpAddress> addr;
        if (ip->size() <= 64) addr = IpAddress::parse(*ip);
        // A few trackers send the raw 4/16 address bytes. Only take that
        // reading when the value cannot be a hostname ("tracker.example" is
        // 15 bytes, "peer.example.org" 16).
        if (!addr && !looks_like_hostname(*ip)) addr = ip_from_bytes(*ip);
        if (!addr) continue;  // hostnames are not worth resolving
        add_peer(out, Endpoint(*addr, static_cast<u16>(*port)));
    }
}

}  // namespace

std::string build_announce_url(std::string_view announce_url, const AnnounceRequest& req) {
    std::string url = strip_fragment(announce_url);
    QueryAppender q(url);
    q.add("info_hash", url_encode(req.info_hash.span()));
    q.add("peer_id", url_encode(req.peer_id.span()));
    q.add("port", req.port);
    q.add("uploaded", req.uploaded);
    q.add("downloaded", req.downloaded);
    q.add("left", req.left);
    if (req.report_corrupt_redundant) {
        q.add("corrupt", req.corrupt);
        q.add("redundant", req.redundant);
    }
    if (req.event != Event::none) q.add("event", event_name(req.event));
    char key[16];
    std::snprintf(key, sizeof(key), "%08X", static_cast<unsigned>(req.key));
    q.add("key", key);
    if (req.compact) q.add("compact", "1");
    if (req.no_peer_id) q.add("no_peer_id", "1");
    if (req.numwant >= 0) q.add("numwant", static_cast<u64>(req.numwant));
    if (!req.tracker_id.empty()) q.add("trackerid", url_encode(req.tracker_id));
    if (req.supportcrypto || req.requirecrypto) q.add("supportcrypto", "1");
    if (req.requirecrypto) q.add("requirecrypto", "1");
    if (req.ipv4 && req.ipv4->unmapped().is_v4()) q.add("ipv4", req.ipv4->unmapped().to_string());
    if (req.ipv6 && req.ipv6->is_v6() && !req.ipv6->is_v4_mapped()) q.add("ipv6", url_encode(req.ipv6->to_string()));
    return url;
}

Error parse_announce_response(ByteSpan body, AnnounceResponse& out) {
    out = AnnounceResponse{};
    BValue v;
    if (Error e = decode_dict(body, v, "tracker response")) return e;

    if (const std::string* fr = v.get_string("failure reason")) {
        out.failure_reason = sanitize_remote_text(*fr);
        if (out.failure_reason.empty()) out.failure_reason = "Tracker refused the request (no reason given)";
    }
    if (const BValue* ri = v.find("retry in")) {
        if (ri->is_int() && ri->as_int() >= 0) {
            out.retry_in_minutes = ri->as_int();
        } else if (ri->is_string() && iequals(trim(ri->as_string()), "never")) {
            out.retry_in_minutes = -1;
        } else if (ri->is_string()) {
            if (auto m = parse_int(ri->as_string()); m && *m >= 0) out.retry_in_minutes = *m;
        }
    }
    if (const std::string* w = v.get_string("warning message")) out.warning_message = sanitize_remote_text(*w);

    constexpr i64 kWeek = 7 * 24 * 3600;
    out.interval = non_negative_or(v, "interval", 0);
    if (out.interval > kWeek) out.interval = kWeek;
    out.min_interval = non_negative_or(v, "min interval", 0);
    if (out.min_interval > kWeek) out.min_interval = kWeek;
    out.complete = non_negative_or(v, "complete", -1);
    out.incomplete = non_negative_or(v, "incomplete", -1);
    out.downloaded = non_negative_or(v, "downloaded", -1);

    if (const std::string* tid = v.get_string("tracker id"); tid && tid->size() <= 256) out.tracker_id = *tid;
    if (const std::string* ext = v.get_string("external ip")) {
        if (auto ip = ip_from_bytes(*ext)) out.external_ip = ip->unmapped();
    }

    if (const BValue* p = v.find("peers")) parse_peer_value(*p, IpAddress::Family::v4, out.peers);
    if (const BValue* p6 = v.find("peers6")) parse_peer_value(*p6, IpAddress::Family::v6, out.peers);
    return {};
}

std::optional<std::string> scrape_url_from_announce(std::string_view announce_url) {
    std::string url = strip_fragment(announce_url);
    Protocol p = protocol_of(url);
    if (p == Protocol::unsupported) return std::nullopt;
    if (p == Protocol::udp) return url;  // UDP trackers scrape on the same endpoint
    size_t scheme_end = url.find("://");
    if (scheme_end == std::string::npos) return std::nullopt;
    size_t q = url.find('?');
    size_t path_end = q == std::string::npos ? url.size() : q;
    size_t auth_end = url.find('/', scheme_end + 3);
    if (auth_end == std::string::npos || auth_end >= path_end) return std::nullopt;
    size_t slash = url.rfind('/', path_end - 1);
    if (slash == std::string::npos || slash < auth_end) return std::nullopt;
    std::string_view last(url.data() + slash + 1, path_end - slash - 1);
    if (!starts_with(last, "announce")) return std::nullopt;
    return url.substr(0, slash + 1) + "scrape" + url.substr(slash + 1 + 8);
}

std::string build_scrape_url(std::string_view scrape_url, std::span<const Hash20> hashes) {
    std::string url = strip_fragment(scrape_url);
    QueryAppender q(url);
    for (const auto& h : hashes) q.add("info_hash", url_encode(h.span()));
    return url;
}

Error parse_scrape_response(ByteSpan body, ScrapeResponse& out) {
    out = ScrapeResponse{};
    BValue v;
    if (Error e = decode_dict(body, v, "scrape response")) return e;
    if (const std::string* fr = v.get_string("failure reason")) {
        out.failure_reason = sanitize_remote_text(*fr);
        if (out.failure_reason.empty()) out.failure_reason = "Tracker refused the scrape (no reason given)";
    }
    if (const BValue* flags = v.get_dict("flags")) {
        out.min_request_interval = non_negative_or(*flags, "min_request_interval", 0);
    }
    const BValue* files = v.get_dict("files");
    if (!files) return {};
    constexpr size_t kMaxFiles = 1000;
    for (const auto& [key, entry] : files->as_dict()) {
        if (out.files.size() >= kMaxFiles) break;
        if (!entry.is_dict()) continue;
        ScrapeEntry se;
        if (key.size() == 20) {
            se.info_hash = Hash20::from_span(as_bytes(key));
        } else if (key.size() == 40) {
            auto h = Hash20::from_hex(key);
            if (!h) continue;
            se.info_hash = *h;
        } else {
            continue;
        }
        se.complete = non_negative_or(entry, "complete", -1);
        se.incomplete = non_negative_or(entry, "incomplete", -1);
        se.downloaded = non_negative_or(entry, "downloaded", -1);
        out.files.push_back(se);
    }
    return {};
}

std::string describe_http_status(int status) {
    const char* reason = nullptr;
    switch (status) {
        case 301: case 302: case 303: case 307: case 308: reason = "redirect loop or bad redirect"; break;
        case 400: reason = "Bad Request"; break;
        case 401: reason = "Unauthorized"; break;
        case 403: reason = "Forbidden"; break;
        case 404: reason = "Not Found"; break;
        case 405: reason = "Method Not Allowed"; break;
        case 408: reason = "Request Timeout"; break;
        case 410: reason = "Gone"; break;
        case 414: reason = "URI Too Long"; break;
        case 429: reason = "Too Many Requests"; break;
        case 500: reason = "Internal Server Error"; break;
        case 502: reason = "Bad Gateway"; break;
        case 503: reason = "Service Unavailable"; break;
        case 504: reason = "Gateway Timeout"; break;
        case 520: case 521: case 522: case 523: case 524: case 525: case 526:
            reason = "tracker unreachable behind Cloudflare"; break;
        default: break;
    }
    std::string s = "Tracker returned HTTP " + std::to_string(status);
    if (reason) {
        s += " (";
        s += reason;
        s += ")";
    }
    return s;
}

}  // namespace mn::tracker
