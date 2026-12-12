#include "dht/krpc.hpp"

#include <algorithm>

#include "base/bencode.hpp"

namespace mn::dht {

namespace {

constexpr size_t kMaxVersionSize = 16;
constexpr size_t kMaxMethodName = 32;
constexpr size_t kMaxErrorMessage = 256;

// A DHT message is a dict -> dict -> list -> string at most; leave a little
// slack. The item cap is generous for a 4 KiB datagram.
const BDecodeOptions kDecodeOptions = [] {
    BDecodeOptions o;
    o.max_depth = 6;
    o.max_items = 4096;
    o.allow_trailing = false;
    return o;
}();

bool fail(std::string* why, const char* what) {
    if (why) *why = what;
    return false;
}

std::optional<Endpoint> compact_endpoint(const std::string& s) {
    if (s.size() == 6) return Endpoint::from_compact_v4(as_bytes(s));
    if (s.size() == 18) return Endpoint::from_compact_v6(as_bytes(s));
    return std::nullopt;
}

bool read_id(const BValue& d, std::string_view key, NodeId& out) {
    const std::string* s = d.get_string(key);
    if (!s || s->size() != NodeId::size()) return false;
    out = NodeId::from_span(as_bytes(*s));
    return true;
}

bool read_flag(const BValue& d, std::string_view key) {
    auto v = d.get_int(key);
    return v && *v != 0;
}

void parse_nodes(const BValue& d, Message& m) {
    if (const std::string* s = d.get_string("nodes")) {
        m.nodes_present = true;
        m.nodes = parse_compact_nodes(as_bytes(*s), IpAddress::Family::v4, kMaxNodesPerKey);
    }
    if (const std::string* s = d.get_string("nodes6")) {
        m.nodes6_present = true;
        m.nodes6 = parse_compact_nodes(as_bytes(*s), IpAddress::Family::v6, kMaxNodesPerKey);
    }
}

void parse_args(const BValue& a, Message& m) {
    m.has_id = read_id(a, "id", m.id);
    switch (m.method) {
        case Method::find_node:
            m.has_target = read_id(a, "target", m.target);
            break;
        case Method::get_peers:
        case Method::announce_peer:
            m.has_target = read_id(a, "info_hash", m.target);
            break;
        default:
            m.has_target = read_id(a, "target", m.target) || read_id(a, "info_hash", m.target);
            break;
    }
    if (const BValue::List* want = a.get_list("want")) {
        for (const BValue& w : *want) {
            if (!w.is_string()) continue;
            if (w.as_string() == "n4") m.want_v4 = true;
            if (w.as_string() == "n6") m.want_v6 = true;
        }
    }
    if (const std::string* tok = a.get_string("token"); tok && tok->size() <= kMaxTokenSize) m.token = *tok;
    if (auto port = a.get_int("port"); port && *port > 0 && *port <= 65535) {
        m.has_port = true;
        m.port = static_cast<u16>(*port);
    }
    m.implied_port = read_flag(a, "implied_port");
    m.seed = read_flag(a, "seed");
    m.scrape = read_flag(a, "scrape");
    m.noseed = read_flag(a, "noseed");
}

void parse_response(const BValue& r, Message& m) {
    m.has_id = read_id(r, "id", m.id);
    parse_nodes(r, m);
    if (const BValue::List* values = r.get_list("values")) {
        m.values_present = true;
        for (const BValue& v : *values) {
            if (m.values.size() >= kMaxValues) break;
            if (!v.is_string()) continue;
            if (auto ep = compact_endpoint(v.as_string())) m.values.push_back(*ep);
        }
    }
    if (const std::string* tok = r.get_string("token"); tok && tok->size() <= kMaxTokenSize) m.token = *tok;
    if (const std::string* s = r.get_string("BFsd")) m.bf_seeds = ScrapeBloom::from_bytes(as_bytes(*s));
    if (const std::string* s = r.get_string("BFpe")) m.bf_peers = ScrapeBloom::from_bytes(as_bytes(*s));
    // BEP 42 puts "ip" at the top level, but a few old implementations put it here.
    if (!m.ip) {
        if (const std::string* ip = r.get_string("ip")) m.ip = compact_endpoint(*ip);
    }
}

void parse_error(const BValue& root, Message& m) {
    const BValue* e = root.find("e");
    if (!e) return;
    if (e->is_list()) {
        for (const BValue& v : e->as_list()) {
            if (v.is_int() && m.error_code == 0) {
                const i64 c = v.as_int();
                m.error_code = (c > 0 && c < 100000) ? static_cast<int>(c) : 0;
            } else if (v.is_string() && m.error_message.empty()) {
                m.error_message = v.as_string().substr(0, kMaxErrorMessage);
            }
        }
    } else if (e->is_string()) {
        m.error_message = e->as_string().substr(0, kMaxErrorMessage);
    }
}

std::string compact(const Endpoint& ep) {
    std::string s;
    ep.append_compact(s);
    return s;
}

std::string compact_nodes(const std::vector<NodeInfo>& nodes) {
    std::string s;
    for (const NodeInfo& n : nodes) append_compact_node(s, n);
    return s;
}

}  // namespace

const char* method_name(Method m) {
    switch (m) {
        case Method::ping: return "ping";
        case Method::find_node: return "find_node";
        case Method::get_peers: return "get_peers";
        case Method::announce_peer: return "announce_peer";
        case Method::unknown: break;
    }
    return "unknown";
}

Method method_from_name(std::string_view name) {
    if (name == "ping") return Method::ping;
    if (name == "find_node") return Method::find_node;
    if (name == "get_peers") return Method::get_peers;
    if (name == "announce_peer") return Method::announce_peer;
    return Method::unknown;
}

void append_compact_node(std::string& out, const NodeInfo& n) {
    out.append(n.id.view());
    n.ep.append_compact(out);
}

std::vector<NodeInfo> parse_compact_nodes(ByteSpan data, IpAddress::Family family, size_t max) {
    const size_t stride = family == IpAddress::Family::v4 ? 26 : 38;
    const size_t n = std::min(data.size() / stride, max);
    std::vector<NodeInfo> out;
    out.reserve(n);
    for (size_t i = 0; i < n; ++i) {
        ByteSpan e = data.subspan(i * stride, stride);
        NodeInfo ni;
        ni.id = NodeId::from_span(e.first(20));
        auto ep = family == IpAddress::Family::v4 ? Endpoint::from_compact_v4(e.subspan(20))
                                                  : Endpoint::from_compact_v6(e.subspan(20));
        if (!ep) continue;
        ni.ep = *ep;
        out.push_back(ni);
    }
    return out;
}

bool parse_message(ByteSpan data, Message& m, std::string* why) {
    m = Message{};
    if (data.empty() || data[0] != 'd') return fail(why, "not a bencoded dictionary");
    if (data.size() > kMaxPacketSize) return fail(why, "datagram too large");
    BValue root;
    std::string err;
    if (!bdecode(data, root, &err, nullptr, kDecodeOptions)) {
        if (why) *why = "bdecode: " + err;
        return false;
    }
    if (!root.is_dict()) return fail(why, "not a dictionary");

    const std::string* t = root.get_string("t");
    if (!t || t->empty() || t->size() > kMaxTransactionIdSize) return fail(why, "missing or invalid 't'");
    const std::string* y = root.get_string("y");
    if (!y || y->size() != 1) return fail(why, "missing or invalid 'y'");
    m.tid = *t;
    if (const std::string* v = root.get_string("v")) m.version = v->substr(0, kMaxVersionSize);
    m.read_only = read_flag(root, "ro");
    if (const std::string* ip = root.get_string("ip")) m.ip = compact_endpoint(*ip);

    switch ((*y)[0]) {
        case 'q': {
            m.type = MessageType::query;
            const std::string* q = root.get_string("q");
            if (!q || q->empty() || q->size() > kMaxMethodName) return fail(why, "missing or invalid 'q'");
            m.method_name = *q;
            m.method = method_from_name(*q);
            const BValue* a = root.get_dict("a");
            if (!a) return fail(why, "query without 'a'");
            parse_args(*a, m);
            return true;
        }
        case 'r': {
            m.type = MessageType::response;
            const BValue* r = root.get_dict("r");
            if (!r) return fail(why, "response without 'r'");
            parse_response(*r, m);
            return true;
        }
        case 'e':
            m.type = MessageType::error;
            parse_error(root, m);
            return true;
        default:
            return fail(why, "unknown message type");
    }
}

std::string encode_message(const Message& m) {
    BValue root = BValue::make_dict();
    root.set("t", m.tid);
    if (!m.version.empty()) root.set("v", m.version);
    switch (m.type) {
        case MessageType::query: {
            root.set("y", "q");
            root.set("q", m.method == Method::unknown ? m.method_name : std::string(method_name(m.method)));
            BValue a = BValue::make_dict();
            if (m.has_id) a.set("id", m.id.view());
            if (m.has_target) {
                const bool info_hash = m.method == Method::get_peers || m.method == Method::announce_peer;
                a.set(info_hash ? "info_hash" : "target", m.target.view());
            }
            if (m.want_v4 || m.want_v6) {
                BValue want = BValue::make_list();
                if (m.want_v4) want.push("n4");
                if (m.want_v6) want.push("n6");
                a.set("want", std::move(want));
            }
            if (!m.token.empty()) a.set("token", m.token);
            if (m.has_port) a.set("port", static_cast<i64>(m.port));
            if (m.implied_port) a.set("implied_port", 1);
            if (m.seed) a.set("seed", 1);
            if (m.scrape) a.set("scrape", 1);
            if (m.noseed) a.set("noseed", 1);
            root.set("a", std::move(a));
            if (m.read_only) root.set("ro", 1);
            break;
        }
        case MessageType::response: {
            root.set("y", "r");
            BValue r = BValue::make_dict();
            if (m.has_id) r.set("id", m.id.view());
            if (m.nodes_present || !m.nodes.empty()) r.set("nodes", compact_nodes(m.nodes));
            if (m.nodes6_present || !m.nodes6.empty()) r.set("nodes6", compact_nodes(m.nodes6));
            if (m.values_present || !m.values.empty()) {
                BValue values = BValue::make_list();
                for (const Endpoint& ep : m.values) values.push(compact(ep));
                r.set("values", std::move(values));
            }
            if (!m.token.empty()) r.set("token", m.token);
            if (m.bf_seeds) r.set("BFsd", m.bf_seeds->span());
            if (m.bf_peers) r.set("BFpe", m.bf_peers->span());
            root.set("r", std::move(r));
            if (m.ip) root.set("ip", compact(*m.ip));
            break;
        }
        case MessageType::error: {
            root.set("y", "e");
            BValue e = BValue::make_list();
            e.push(static_cast<i64>(m.error_code));
            e.push(m.error_message);
            root.set("e", std::move(e));
            if (m.ip) root.set("ip", compact(*m.ip));
            break;
        }
    }
    return bencode(root);
}

}  // namespace mn::dht
