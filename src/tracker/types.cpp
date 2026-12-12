#include "tracker/types.hpp"

#include "base/encoding.hpp"

namespace mn::tracker {

const char* event_name(Event e) {
    switch (e) {
        case Event::none: return "";
        case Event::completed: return "completed";
        case Event::started: return "started";
        case Event::stopped: return "stopped";
    }
    return "";
}

const char* protocol_name(Protocol p) {
    switch (p) {
        case Protocol::http: return "HTTP";
        case Protocol::https: return "HTTPS";
        case Protocol::udp: return "UDP";
        case Protocol::unsupported: return "unsupported";
    }
    return "unsupported";
}

std::string sanitize_remote_text(std::string_view s, size_t max_len) {
    std::string valid = utf8_sanitize(s);
    std::string out;
    out.reserve(valid.size() < max_len ? valid.size() : max_len);
    bool pending_space = false;
    for (char ch : valid) {
        auto c = static_cast<unsigned char>(ch);
        bool space = c < 0x20 || c == 0x7f || c == ' ';
        if (space) {
            pending_space = !out.empty();
            continue;
        }
        if (pending_space) {
            out += ' ';
            pending_space = false;
        }
        out += ch;
    }
    if (out.size() > max_len) {
        size_t cut = max_len;
        // Do not split a UTF-8 sequence: back up to a lead byte.
        while (cut > 0 && (static_cast<unsigned char>(out[cut]) & 0xC0) == 0x80) --cut;
        out.resize(cut);
        out += "\xE2\x80\xA6";  // …
    }
    return out;
}

bool plausible_peer(const Endpoint& e) {
    if (e.port == 0) return false;
    IpAddress a = e.addr.unmapped();
    if (a.is_unspecified() || a.is_multicast()) return false;
    if (a.is_v4() && (a.bytes()[0] == 0 || a.bytes()[0] >= 240)) return false;  // 0/8, class E, broadcast
    return true;
}

}  // namespace mn::tracker
