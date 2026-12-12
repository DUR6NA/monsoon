// Random and mutated input must never crash the parser or the node, and the
// node must stay within its memory caps.
#include <map>

#include "base/bencode.hpp"
#include "base/test.hpp"
#include "dht/node_id.hpp"
#include "dht_test_util.hpp"

using namespace mn;
using namespace mn::dht;
using namespace mn::dht::testing;

namespace {

u64 rnd(u64 n) { return n ? random_range(0, n - 1) : 0; }

std::string random_bytes_str(size_t n) {
    std::string s(n, '\0');
    for (char& c : s) c = static_cast<char>(random_u32());
    return s;
}

const char* const kKeys[] = {"t",     "y",      "q",      "a",     "r",    "e",     "id",   "target",
                             "info_hash", "nodes", "nodes6", "values", "token", "port", "implied_port", "want",
                             "ip",    "ro",     "v",      "seed",  "scrape", "noseed", "BFsd", "BFpe"};
const char* const kWords[] = {"q", "r", "e", "ping", "find_node", "get_peers", "announce_peer", "n4", "n6", "x"};

std::string gen_value(int depth);

std::string gen_string() {
    static const size_t kLens[] = {0, 1, 2, 4, 6, 18, 20, 26, 38, 52, 76, 256};
    std::string s;
    switch (rnd(3)) {
        case 0: s = kWords[rnd(std::size(kWords))]; break;
        case 1: s = random_bytes_str(kLens[rnd(std::size(kLens))]); break;
        default: s = random_bytes_str(rnd(40)); break;
    }
    return std::to_string(s.size()) + ":" + s;
}

std::string gen_dict(int depth) {
    std::map<std::string, std::string> kv;
    const size_t n = rnd(8);
    for (size_t i = 0; i < n; ++i) kv[kKeys[rnd(std::size(kKeys))]] = gen_value(depth + 1);
    std::string out = "d";
    for (auto& [k, v] : kv) out += std::to_string(k.size()) + ":" + k + v;
    return out + "e";
}

std::string gen_value(int depth) {
    switch (rnd(depth > 4 ? 2 : 4)) {
        case 0: {
            static const i64 kInts[] = {0, 1, -1, 6881, 65535, 65536, 201, 204, INT64_MAX, INT64_MIN + 1};
            return "i" + std::to_string(rnd(2) ? kInts[rnd(std::size(kInts))] : static_cast<i64>(random_u32())) + "e";
        }
        case 1: return gen_string();
        case 2: {
            std::string out = "l";
            const size_t n = rnd(6);
            for (size_t i = 0; i < n; ++i) out += gen_value(depth + 1);
            return out + "e";
        }
        default: return gen_dict(depth);
    }
}

// A KRPC-shaped message with random content, optionally with a given tid.
std::string gen_krpc(const std::string& tid) {
    std::map<std::string, std::string> kv;
    kv["t"] = std::to_string(tid.size()) + ":" + tid;
    static const char* kY[] = {"q", "r", "e", "x"};
    kv["y"] = std::string("1:") + kY[rnd(4)];
    if (rnd(2)) kv["q"] = gen_string();
    kv[rnd(2) ? "a" : "r"] = gen_dict(1);
    if (rnd(4) == 0) kv["e"] = gen_value(1);
    if (rnd(4) == 0) kv["ip"] = gen_string();
    std::string out = "d";
    for (auto& [k, v] : kv) out += std::to_string(k.size()) + ":" + k + v;
    return out + "e";
}

std::string mutate(std::string s) {
    const size_t edits = 1 + rnd(4);
    for (size_t e = 0; e < edits && !s.empty(); ++e) {
        const size_t pos = rnd(s.size());
        switch (rnd(5)) {
            case 0: s[pos] = static_cast<char>(random_u32()); break;
            case 1: s.erase(pos, 1 + rnd(8)); break;
            case 2: s.insert(pos, random_bytes_str(1 + rnd(8))); break;
            case 3: s.resize(pos); break;
            default: s.insert(pos, s.substr(rnd(s.size()), rnd(16))); break;
        }
    }
    return s;
}

std::vector<std::string> seed_messages() {
    std::vector<std::string> out = {
        "d1:ad2:id20:abcdefghij0123456789e1:q4:ping1:t2:aa1:y1:qe",
        "d1:ad2:id20:abcdefghij01234567896:target20:mnopqrstuvwxyz1234564:wantl2:n42:n6ee1:q9:find_node1:t2:aa1:y1:qe",
        "d1:ad2:id20:abcdefghij01234567899:info_hash20:mnopqrstuvwxyz1234566:noseedi1e6:scrapei1ee1:q9:get_peers1:t2:"
        "aa1:y1:qe",
        "d1:ad2:id20:abcdefghij012345678912:implied_porti1e9:info_hash20:mnopqrstuvwxyz1234564:porti6881e5:token8:"
        "aoeusnthe1:q13:announce_peer1:t2:aa1:y1:qe",
        "d1:rd2:id20:abcdefghij01234567895:token8:aoeusnth6:valuesl6:axje.u6:idhtnmee1:t2:aa1:y1:re",
        "d1:eli201e23:A Generic Error Ocurrede1:t2:aa1:y1:ee",
    };
    Message r;
    r.type = MessageType::response;
    r.tid = "abcd";
    r.has_id = true;
    r.id = random_node_id();
    for (int i = 0; i < 8; ++i) {
        r.nodes.push_back(NodeInfo{random_node_id(), Endpoint(IpAddress::v4(random_u32()), 6881)});
        r.values.push_back(Endpoint(IpAddress::v4(random_u32()), 1));
    }
    r.nodes6.push_back(NodeInfo{random_node_id(), ep("[2001:db8::1]:1")});
    r.token = "tok";
    r.bf_seeds = ScrapeBloom{};
    r.ip = ep("1.2.3.4:5");
    out.push_back(encode_message(r));
    return out;
}

}  // namespace

TEST(fuzz_parser_roundtrip) {
    const auto seeds = seed_messages();
    for (int i = 0; i < 30000; ++i) {
        std::string in;
        switch (rnd(4)) {
            case 0: in = random_bytes_str(rnd(200)); break;
            case 1: in = mutate(seeds[rnd(seeds.size())]); break;
            case 2: in = gen_krpc(random_bytes_str(1 + rnd(6))); break;
            default: in = gen_value(0); break;
        }
        Message m;
        if (!parse_message(as_bytes(in), m)) continue;
        // Whatever parses must re-encode into something that parses to the same encoding.
        const std::string once = encode_message(m);
        Message again;
        REQUIRE(parse_message(as_bytes(once), again));
        CHECK_EQ(encode_message(again), once);
    }
}

TEST(fuzz_node_never_crashes) {
    Harness h;
    h.node->bootstrap({ep("9.9.9.9:6881"), ep("9.9.9.10:6881")}, h.now);
    for (int i = 0; i < 4; ++i) h.node->get_peers(random_node_id(), h.now, {}, {});
    const auto seeds = seed_messages();
    std::vector<std::pair<Endpoint, std::string>> outstanding;  // (to, tid) of queries the node sent
    const Endpoint sources[] = {ep("9.9.9.9:6881"), ep("9.9.9.10:6881"), ep("1.2.3.4:1"), ep("1.2.3.4:0"),
                                ep("10.0.0.1:6881"), ep("255.255.255.255:1")};
    for (int i = 0; i < 60000; ++i) {
        std::string in;
        Endpoint from = sources[rnd(std::size(sources))];
        switch (rnd(5)) {
            case 0: in = (rnd(2) ? "d" : "") + random_bytes_str(rnd(300)); break;
            case 1: in = mutate(seeds[rnd(seeds.size())]); break;
            case 2: in = gen_krpc(random_bytes_str(1 + rnd(5))); break;
            default:
                // Hostile replies to real outstanding queries.
                if (!outstanding.empty()) {
                    auto& [to, tid] = outstanding[rnd(outstanding.size())];
                    from = to;
                    in = rnd(3) ? gen_krpc(tid) : mutate(gen_krpc(tid));
                } else {
                    in = gen_krpc("abcd");
                }
                break;
        }
        h.node->on_packet(from, as_bytes(in), h.now);
        if (i % 500 == 0) {
            h.tick(std::chrono::milliseconds(700));
            if (i % 5000 == 0) h.node->get_peers(random_node_id(), h.now, {}, {});
        }
        for (auto& [to, bytes] : h.out) {
            Message m;
            if (parse_message(bytes, m) && m.type == MessageType::query) {
                outstanding.emplace_back(to, m.tid);
                if (outstanding.size() > 512) outstanding.erase(outstanding.begin());
            }
            CHECK(bytes.size() <= size_t{1500});
        }
        h.out.clear();
    }
    const Stats st = h.node->stats();
    CHECK(st.outstanding_queries <= size_t{2048});
    CHECK(st.packets_in > 0);
    // State loading is equally robust.
    const Bytes saved = h.node->save_state();
    const std::string saved_str(saved.begin(), saved.end());
    for (int i = 0; i < 3000; ++i) {
        const std::string s = rnd(2) ? gen_dict(0) : mutate(saved_str);
        (void)h.node->load_state(as_bytes(s), h.now);
    }
    h.tick();
}
