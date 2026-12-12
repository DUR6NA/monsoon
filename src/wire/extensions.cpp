#include "wire/extensions.hpp"

#include <algorithm>
#include <cstring>
#include <format>

#include "base/byte_io.hpp"
#include "base/encoding.hpp"
#include "base/random.hpp"
#include "wire/messages.hpp"

namespace mn::wire {

namespace {

constexpr size_t kMaxExtNames = 128;
constexpr size_t kMaxExtNameLen = 64;
constexpr size_t kMaxClientLen = 128;

BDecodeOptions small_dict_options() {
    BDecodeOptions o;
    o.max_depth = 8;
    o.max_items = 4096;
    o.allow_trailing = true;  // some clients append garbage; we only read the first value
    return o;
}

Error proto(std::string detail) { return Error(Errc::protocol_error, std::move(detail)); }

void append_extended(Bytes& out, u8 ext_id, std::string_view payload) {
    encode_extended(out, ext_id, as_bytes(payload));
}

std::string ip_bytes(const IpAddress& a) {
    ByteSpan s = a.span();
    return std::string(reinterpret_cast<const char*>(s.data()), s.size());
}

std::optional<IpAddress> ip_from(const std::string& s) {
    if (s.size() == 4)
        return IpAddress::v4(static_cast<u8>(s[0]), static_cast<u8>(s[1]), static_cast<u8>(s[2]),
                             static_cast<u8>(s[3]));
    if (s.size() == 16) {
        std::array<u8, 16> b;
        std::memcpy(b.data(), s.data(), 16);
        return IpAddress::v6(b);
    }
    return std::nullopt;
}

}  // namespace

// ---- extended handshake -----------------------------------------------------

u8 ExtendedHandshake::id_of(std::string_view name) const {
    for (const auto& [n, id] : m)
        if (n == name) return id;
    return 0;
}

void ExtendedHandshake::set_id(std::string_view name, u8 id) {
    for (auto& [n, v] : m)
        if (n == name) {
            v = id;
            return;
        }
    m.emplace_back(std::string(name), id);
}

std::string extended_handshake_payload(const ExtendedHandshake& hs) {
    BValue d = BValue::make_dict();
    BValue mdict = BValue::make_dict();
    for (const auto& [name, id] : hs.m) mdict.set(name, BValue(static_cast<i64>(id)));
    d.set("m", std::move(mdict));
    if (hs.listen_port) d.set("p", BValue(static_cast<i64>(*hs.listen_port)));
    if (!hs.client.empty()) d.set("v", BValue(hs.client));
    if (hs.your_ip) d.set("yourip", BValue(ip_bytes(*hs.your_ip)));
    if (hs.ipv4 && hs.ipv4->is_v4()) d.set("ipv4", BValue(ip_bytes(*hs.ipv4)));
    if (hs.ipv6 && hs.ipv6->is_v6()) d.set("ipv6", BValue(ip_bytes(*hs.ipv6)));
    if (hs.reqq) d.set("reqq", BValue(static_cast<i64>(*hs.reqq)));
    if (hs.metadata_size) d.set("metadata_size", BValue(static_cast<i64>(*hs.metadata_size)));
    if (hs.upload_only) d.set("upload_only", BValue(1));
    if (hs.complete_ago) d.set("complete_ago", BValue(*hs.complete_ago));
    if (hs.prefers_encryption) d.set("e", BValue(*hs.prefers_encryption ? 1 : 0));
    return bencode(d);
}

void encode_extended_handshake(Bytes& out, const ExtendedHandshake& hs) {
    append_extended(out, ext::handshake, extended_handshake_payload(hs));
}

Error parse_extended_handshake(ByteSpan payload, ExtendedHandshake& out) {
    out = ExtendedHandshake{};
    BValue root;
    std::string err;
    if (!bdecode(payload, root, &err, nullptr, small_dict_options()))
        return proto("extended handshake is not valid bencoding: " + err);
    if (!root.is_dict()) return proto("extended handshake is not a dictionary");

    if (const BValue* m = root.get_dict("m")) {
        for (const auto& [name, v] : m->as_dict()) {
            if (out.m.size() >= kMaxExtNames) break;
            if (name.empty() || name.size() > kMaxExtNameLen || !v.is_int()) continue;
            i64 id = v.as_int();
            if (id < 0 || id > 255) continue;
            out.m.emplace_back(name, static_cast<u8>(id));
        }
    }
    if (auto p = root.get_int("p"); p && *p > 0 && *p <= 65535) out.listen_port = static_cast<u16>(*p);
    if (const std::string* v = root.get_string("v")) {
        std::string_view s(*v);
        if (s.size() > kMaxClientLen) s = s.substr(0, kMaxClientLen);
        out.client = utf8_sanitize(s);
    }
    if (const std::string* s = root.get_string("yourip")) out.your_ip = ip_from(*s);
    if (const std::string* s = root.get_string("ipv4"); s && s->size() == 4) out.ipv4 = ip_from(*s);
    if (const std::string* s = root.get_string("ipv6"); s && s->size() == 16) out.ipv6 = ip_from(*s);
    if (auto q = root.get_int("reqq"); q && *q > 0) out.reqq = static_cast<u32>(std::min<i64>(*q, 65535));
    if (auto ms = root.get_int("metadata_size"); ms && *ms > 0 && *ms <= (i64{1} << 31))
        out.metadata_size = static_cast<u64>(*ms);
    if (auto u = root.get_int("upload_only")) out.upload_only = *u != 0;
    if (auto c = root.get_int("complete_ago"); c && *c >= -1) out.complete_ago = *c;
    if (auto e = root.get_int("e")) out.prefers_encryption = *e != 0;
    out.dict = std::move(root);
    return {};
}

// ---- ut_metadata ----------------------------------------------------------------

Error parse_metadata_message(ByteSpan payload, MetadataMessage& out) {
    out = MetadataMessage{};
    BValue hdr;
    std::string err;
    size_t consumed = 0;
    if (!bdecode(payload, hdr, &err, &consumed, small_dict_options()))
        return proto("ut_metadata header is not valid bencoding: " + err);
    if (!hdr.is_dict()) return proto("ut_metadata header is not a dictionary");
    auto type = hdr.get_int("msg_type");
    auto piece = hdr.get_int("piece");
    if (!type || !piece) return proto("ut_metadata message lacks msg_type or piece");
    if (*piece < 0 || *piece >= (i64{1} << 31) / metadata_piece_size)
        return proto(std::format("ut_metadata piece {} out of range", *piece));
    out.piece = static_cast<u32>(*piece);
    switch (*type) {
        case 0:
            out.type = MetadataMsgType::request;
            return {};
        case 2:
            out.type = MetadataMsgType::reject;
            return {};
        case 1: {
            out.type = MetadataMsgType::data;
            auto total = hdr.get_int("total_size");
            if (!total || *total <= 0 || *total > (i64{1} << 31))
                return proto("ut_metadata data message has an invalid total_size");
            out.total_size = static_cast<u64>(*total);
            out.data = payload.subspan(consumed);
            if (out.data.empty() || out.data.size() > metadata_piece_size)
                return proto(std::format("ut_metadata data piece has {} bytes", out.data.size()));
            if (out.piece >= metadata_num_pieces(out.total_size))
                return proto(std::format("ut_metadata piece {} beyond total_size {}", out.piece, out.total_size));
            u64 expect = std::min<u64>(metadata_piece_size, out.total_size - u64{out.piece} * metadata_piece_size);
            if (out.data.size() != expect)
                return proto(std::format("ut_metadata piece {} has {} bytes, expected {}", out.piece,
                                         out.data.size(), expect));
            return {};
        }
        default:
            return Error(Errc::unsupported, std::format("unknown ut_metadata msg_type {}", *type));
    }
}

namespace {
std::string metadata_header(int type, u32 piece, std::optional<u64> total) {
    BValue d = BValue::make_dict();
    d.set("msg_type", BValue(type));
    d.set("piece", BValue(static_cast<i64>(piece)));
    if (total) d.set("total_size", BValue(static_cast<i64>(*total)));
    return bencode(d);
}
}  // namespace

void encode_metadata_request(Bytes& out, u8 peer_ext_id, u32 piece) {
    append_extended(out, peer_ext_id, metadata_header(0, piece, std::nullopt));
}
void encode_metadata_reject(Bytes& out, u8 peer_ext_id, u32 piece) {
    append_extended(out, peer_ext_id, metadata_header(2, piece, std::nullopt));
}
void encode_metadata_data(Bytes& out, u8 peer_ext_id, u32 piece, u64 total_size, ByteSpan data) {
    std::string hdr = metadata_header(1, piece, total_size);
    Bytes payload;
    payload.reserve(hdr.size() + data.size());
    payload.insert(payload.end(), hdr.begin(), hdr.end());
    payload.insert(payload.end(), data.begin(), data.end());
    encode_extended(out, peer_ext_id, payload);
}

// ---- ut_pex ---------------------------------------------------------------------

namespace {
bool pex_addr_ok(const Endpoint& e) {
    if (e.port == 0 || e.addr.is_unspecified() || e.addr.is_multicast()) return false;
    if (e.addr.is_v4() && e.addr.v4_host_order() == 0xFFFFFFFFu) return false;  // broadcast
    return true;
}

Error read_pex_list(const BValue& root, const char* key, IpAddress::Family fam, size_t limit,
                    std::vector<Endpoint>& eps) {
    eps.clear();
    const std::string* s = root.get_string(key);
    if (!s) return {};
    size_t stride = fam == IpAddress::Family::v4 ? 6 : 18;
    if (s->size() % stride != 0) return proto(std::format("ut_pex '{}' length {} is not a multiple of {}", key, s->size(), stride));
    size_t n = s->size() / stride;
    if (n > limit) return proto(std::format("ut_pex '{}' has {} entries, limit {}", key, n, limit));
    ByteSpan b = as_bytes(*s);
    for (size_t i = 0; i < n; ++i) {
        auto e = fam == IpAddress::Family::v4 ? Endpoint::from_compact_v4(b.subspan(i * 6, 6))
                                              : Endpoint::from_compact_v6(b.subspan(i * 18, 18));
        eps.push_back(e ? *e : Endpoint{});  // invalid entries are filtered by the caller (keeps flag alignment)
    }
    return {};
}
}  // namespace

Error parse_pex(ByteSpan payload, PexMessage& out, const PexLimits& limits) {
    out = PexMessage{};
    BValue root;
    std::string err;
    if (!bdecode(payload, root, &err, nullptr, small_dict_options()))
        return proto("ut_pex message is not valid bencoding: " + err);
    if (!root.is_dict()) return proto("ut_pex message is not a dictionary");

    std::vector<Endpoint> eps;
    struct AddSpec {
        const char* list;
        const char* flags;
        IpAddress::Family fam;
    };
    for (const AddSpec& spec : {AddSpec{"added", "added.f", IpAddress::Family::v4},
                                AddSpec{"added6", "added6.f", IpAddress::Family::v6}}) {
        if (Error e = read_pex_list(root, spec.list, spec.fam, limits.max_added, eps)) return e;
        const std::string* f = root.get_string(spec.flags);
        for (size_t i = 0; i < eps.size(); ++i) {
            if (!pex_addr_ok(eps[i])) continue;
            u8 flags = (f && i < f->size()) ? static_cast<u8>((*f)[i]) : u8{0};
            out.added.push_back({eps[i], flags});
        }
    }
    for (auto [key, fam] : {std::pair{"dropped", IpAddress::Family::v4}, std::pair{"dropped6", IpAddress::Family::v6}}) {
        if (Error e = read_pex_list(root, key, fam, limits.max_dropped, eps)) return e;
        for (const Endpoint& ep : eps)
            if (pex_addr_ok(ep)) out.dropped.push_back(ep);
    }
    return {};
}

void encode_pex(Bytes& out, u8 peer_ext_id, const PexMessage& msg) {
    std::string added, added_f, added6, added6_f, dropped, dropped6;
    for (const PexPeer& p : msg.added) {
        if (p.endpoint.is_v4()) {
            p.endpoint.append_compact(added);
            added_f.push_back(static_cast<char>(p.flags));
        } else {
            p.endpoint.append_compact(added6);
            added6_f.push_back(static_cast<char>(p.flags));
        }
    }
    for (const Endpoint& e : msg.dropped) e.append_compact(e.is_v4() ? dropped : dropped6);
    BValue d = BValue::make_dict();
    // Always present (even empty), as libtorrent and uTorrent send them.
    d.set("added", BValue(std::move(added)));
    d.set("added.f", BValue(std::move(added_f)));
    d.set("dropped", BValue(std::move(dropped)));
    if (!added6.empty()) {
        d.set("added6", BValue(std::move(added6)));
        d.set("added6.f", BValue(std::move(added6_f)));
    }
    if (!dropped6.empty()) d.set("dropped6", BValue(std::move(dropped6)));
    append_extended(out, peer_ext_id, bencode(d));
}

// ---- ut_holepunch -------------------------------------------------------------------

const char* holepunch_error_name(HolepunchError e) {
    switch (e) {
        case HolepunchError::none: return "no error";
        case HolepunchError::no_such_peer: return "no such peer";
        case HolepunchError::not_connected: return "not connected to that peer";
        case HolepunchError::no_support: return "peer does not support holepunch";
        case HolepunchError::no_self: return "target is the relaying peer";
    }
    return "unknown holepunch error";
}

Error parse_holepunch(ByteSpan payload, HolepunchMessage& out) {
    out = HolepunchMessage{};
    ByteReader r(payload);
    u8 type = r.u8_();
    u8 addr_type = r.u8_();
    if (!r.ok()) return proto("ut_holepunch message too short");
    if (type > 2) return Error(Errc::unsupported, std::format("unknown ut_holepunch msg_type {}", type));
    if (addr_type > 1) return proto(std::format("ut_holepunch: invalid addr_type {}", addr_type));
    size_t alen = addr_type == 0 ? 4 : 16;
    ByteSpan addr = r.bytes(alen);
    u16 port = r.u16_();
    u32 err = r.u32_();
    if (!r.ok()) return proto("ut_holepunch message truncated");
    if (addr_type == 0) {
        out.endpoint = Endpoint(IpAddress::v4(addr[0], addr[1], addr[2], addr[3]), port);
    } else {
        std::array<u8, 16> b;
        std::memcpy(b.data(), addr.data(), 16);
        out.endpoint = Endpoint(IpAddress::v6(b), port);
    }
    out.type = static_cast<HolepunchType>(type);
    out.error = static_cast<HolepunchError>(err);
    return {};
}

void encode_holepunch(Bytes& out, u8 peer_ext_id, const HolepunchMessage& msg) {
    Bytes p;
    ByteWriter w(p);
    w.u8_(static_cast<u8>(msg.type));
    w.u8_(msg.endpoint.is_v4() ? 0 : 1);
    w.bytes(msg.endpoint.addr.span());
    w.u16_(msg.endpoint.port);
    w.u32_(static_cast<u32>(msg.error));
    encode_extended(out, peer_ext_id, p);
}

// ---- lt_donthave / upload_only ----------------------------------------------------

Error parse_donthave(ByteSpan payload, u32& piece) {
    if (payload.size() != 4) return proto(std::format("lt_donthave payload has {} bytes", payload.size()));
    piece = load_be32(payload.data());
    return {};
}
void encode_donthave(Bytes& out, u8 peer_ext_id, u32 piece) {
    u8 b[4];
    store_be32(b, piece);
    encode_extended(out, peer_ext_id, ByteSpan(b, 4));
}
Error parse_upload_only(ByteSpan payload, bool& upload_only) {
    if (payload.empty()) return proto("upload_only message is empty");
    upload_only = payload[0] != 0;
    return {};
}
void encode_upload_only(Bytes& out, u8 peer_ext_id, bool upload_only) {
    u8 b = upload_only ? 1 : 0;
    encode_extended(out, peer_ext_id, ByteSpan(&b, 1));
}

// ---- peer ids ------------------------------------------------------------------------

Hash20 generate_peer_id(std::string_view prefix) {
    static constexpr char alphabet[] = "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz";
    Hash20 id;
    size_t n = std::min<size_t>(prefix.size(), 20);
    std::memcpy(id.bytes.data(), prefix.data(), n);
    u8 rnd[64];
    size_t used = sizeof(rnd);
    for (size_t i = n; i < 20;) {
        if (used == sizeof(rnd)) {
            random_bytes(rnd);
            used = 0;
        }
        u8 v = rnd[used++];
        if (v >= 248) continue;  // 248 = 4 * 62: reject to keep the distribution uniform
        id.bytes[i++] = static_cast<u8>(alphabet[v % 62]);
    }
    return id;
}

namespace {

// Version character as used in Azureus-style ids: 0-9, then A-Z = 10.., a-z = 36..
int charint(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'A' && c <= 'Z') return 10 + (c - 'A');
    if (c >= 'a' && c <= 'z') return 36 + (c - 'a');
    return -1;
}

bool is_alnum(char c) { return charint(c) >= 0; }
bool is_digit(char c) { return c >= '0' && c <= '9'; }
int strint(const char* p, size_t n) {
    int v = 0;
    for (size_t i = 0; i < n; ++i) {
        if (!is_digit(p[i])) return -1;
        v = v * 10 + (p[i] - '0');
    }
    return v;
}

enum class Fmt : u8 { generic, utorrent, transmission, two_two, web, azureus };

struct AzClient {
    char code[3];
    const char* name;
    Fmt fmt;
};

// Azureus-style "-XXvvvv-" client codes.
constexpr AzClient kAzClients[] = {
    {"7T", "aTorrent", Fmt::generic},        {"AB", "AnyEvent::BitTorrent", Fmt::generic},
    {"AG", "Ares", Fmt::generic},            {"AR", "Arctic", Fmt::generic},
    {"AT", "Artemis", Fmt::generic},         {"AV", "Avicora", Fmt::generic},
    {"AX", "BitPump", Fmt::generic},         {"AZ", "Azureus", Fmt::azureus},
    {"BB", "BitBuddy", Fmt::generic},        {"BC", "BitComet", Fmt::two_two},
    {"BE", "baretorrent", Fmt::generic},     {"BF", "Bitflu", Fmt::generic},
    {"BG", "BTG", Fmt::generic},             {"BI", "BiglyBT", Fmt::generic},
    {"BL", "BitBlinder", Fmt::generic},      {"BN", "Baidu Netdisk", Fmt::generic},
    {"BP", "BitTorrent Pro", Fmt::generic},  {"BR", "BitRocket", Fmt::generic},
    {"BS", "BTSlave", Fmt::generic},         {"BT", "BitTorrent", Fmt::utorrent},
    {"BW", "BitWombat", Fmt::generic},       {"BX", "BittorrentX", Fmt::generic},
    {"CD", "Enhanced CTorrent", Fmt::generic}, {"CT", "CTorrent", Fmt::generic},
    {"DE", "Deluge", Fmt::generic},          {"DP", "Propagate Data Client", Fmt::generic},
    {"EB", "EBit", Fmt::generic},            {"ES", "electric sheep", Fmt::generic},
    {"FC", "FileCroc", Fmt::generic},        {"FD", "Free Download Manager", Fmt::generic},
    {"FT", "FoxTorrent", Fmt::generic},      {"FW", "FrostWire", Fmt::generic},
    {"FX", "Freebox BitTorrent", Fmt::generic}, {"GS", "GSTorrent", Fmt::generic},
    {"HK", "Hekate", Fmt::generic},          {"HL", "Halite", Fmt::generic},
    {"HM", "hMule", Fmt::generic},           {"HN", "Hydranode", Fmt::generic},
    {"IL", "iLivid", Fmt::generic},          {"JS", "Justseed.it", Fmt::generic},
    {"JT", "JavaTorrent", Fmt::generic},     {"KG", "KGet", Fmt::generic},
    {"KT", "KTorrent", Fmt::generic},        {"LC", "LeechCraft", Fmt::generic},
    {"LH", "LH-ABC", Fmt::generic},          {"LP", "Lphant", Fmt::generic},
    {"LT", "libtorrent", Fmt::generic},      {"lt", "rTorrent", Fmt::generic},
    {"LW", "LimeWire", Fmt::generic},        {"MG", "MediaGet", Fmt::generic},
    {"MN", "Monsoon", Fmt::generic},         {"MO", "MonoTorrent", Fmt::generic},
    {"MP", "MooPolice", Fmt::generic},       {"MR", "Miro", Fmt::generic},
    {"MT", "MoonlightTorrent", Fmt::generic}, {"NB", "Net::BitTorrent", Fmt::generic},
    {"NX", "Net Transport", Fmt::generic},   {"OS", "OneSwarm", Fmt::generic},
    {"OT", "OmegaTorrent", Fmt::generic},    {"PB", "Protocol::BitTorrent", Fmt::generic},
    {"PD", "Pando", Fmt::generic},           {"PI", "PicoTorrent", Fmt::generic},
    {"qB", "qBittorrent", Fmt::generic},     {"QD", "QQDownload", Fmt::generic},
    {"QT", "Qt 4 Torrent example", Fmt::generic}, {"RS", "Rufus", Fmt::generic},
    {"RT", "Retriever", Fmt::generic},       {"RZ", "RezTorrent", Fmt::generic},
    {"SB", "Swiftbit", Fmt::generic},        {"SD", "Thunder", Fmt::generic},
    {"SM", "SoMud", Fmt::generic},           {"SP", "BitSpirit", Fmt::generic},
    {"SS", "SwarmScope", Fmt::generic},      {"ST", "SymTorrent", Fmt::generic},
    {"st", "sharktorrent", Fmt::generic},    {"SZ", "Shareaza", Fmt::generic},
    {"TB", "Torch", Fmt::generic},           {"TE", "terasaur Seed Bank", Fmt::generic},
    {"TL", "Tribler", Fmt::generic},         {"TN", "TorrentDotNET", Fmt::generic},
    {"TR", "Transmission", Fmt::transmission}, {"TS", "Torrentstorm", Fmt::generic},
    {"TT", "TuoTu", Fmt::generic},           {"TX", "Tixati", Fmt::generic},
    {"UE", "\xC2\xB5Torrent Embedded", Fmt::utorrent}, {"UL", "uLeecher!", Fmt::generic},
    {"UM", "\xC2\xB5Torrent Mac", Fmt::utorrent}, {"UT", "\xC2\xB5Torrent", Fmt::utorrent},
    {"UW", "\xC2\xB5Torrent Web", Fmt::utorrent}, {"VG", "Vagaa", Fmt::generic},
    {"WD", "WebTorrent Desktop", Fmt::web},  {"WT", "BitLet", Fmt::generic},
    {"WW", "WebTorrent", Fmt::web},          {"WY", "FireTorrent", Fmt::generic},
    {"XF", "Xfplay", Fmt::generic},          {"XL", "Xunlei", Fmt::generic},
    {"XS", "XSwifter", Fmt::generic},        {"XT", "XanTorrent", Fmt::generic},
    {"XX", "Xtorrent", Fmt::generic},        {"ZT", "ZipTorrent", Fmt::generic},
};

// "a.b.c" plus ".d" when the fourth digit is non-zero.
std::string generic_version(const char* v) {
    int a = charint(v[0]), b = charint(v[1]), c = charint(v[2]), d = charint(v[3]);
    if (d > 0) return std::format("{}.{}.{}.{}", a, b, c, d);
    return std::format("{}.{}.{}", a, b, c);
}

std::string az_version(const AzClient& c, const char* v) {
    switch (c.fmt) {
        case Fmt::generic:
        case Fmt::azureus: return generic_version(v);
        case Fmt::utorrent: {
            // Hex version digits ("-BT7a5W-" is 7.10.5), then a build-type letter.
            auto hexint = [](char c) {
                if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
                if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
                return charint(c);
            };
            std::string s = std::format("{}.{}.{}", hexint(v[0]), hexint(v[1]), hexint(v[2]));
            if (v[3] == 'B') s += " Beta";
            else if (v[3] == 'D') s += " Debug";
            else if (v[3] == 'X' || v[3] == 'Z') s += " Dev";
            return s;
        }
        case Fmt::transmission: {
            // Transmission's own scheme (libtransmission/clients.cc).
            if (v[0] == '0' && v[1] == '0' && v[2] == '0') return std::format("0.{}", v[3]);
            if (v[0] == '0' && v[1] == '0') {
                int minor = strint(v + 2, 2);
                if (minor >= 0) return std::format("0.{:02}", minor);
            }
            if (v[0] <= '3') {
                int major = strint(v, 1), minor = strint(v + 1, 2);
                if (major >= 0 && minor >= 0)
                    return std::format("{}.{:02}{}", major, minor, (v[3] == 'Z' || v[3] == 'X') ? "+" : "");
            }
            std::string s = std::format("{}.{}.{}", charint(v[0]), charint(v[1]), charint(v[2]));
            if (v[3] == 'Z' || v[3] == 'X') s += " (Dev)";
            else if (v[3] == 'B') s += " (Beta)";
            return s;
        }
        case Fmt::two_two: {
            int major = strint(v, 2), minor = strint(v + 2, 2);
            if (major < 0 || minor < 0) return generic_version(v);
            return std::format("{}.{:02}", major, minor);
        }
        case Fmt::web: {
            int major = strint(v, 2), minor = strint(v + 2, 2);
            if (major < 0 || minor < 0) return generic_version(v);
            return std::format("{}.{}", major, minor);
        }
    }
    return {};
}

bool printable(char c) { return c >= 0x20 && c < 0x7F; }

std::string unknown_client(const char* id) {
    size_t n_print = 0;
    for (size_t i = 0; i < 8; ++i) n_print += printable(id[i]);
    if (n_print >= 6) {
        std::string s;
        for (size_t i = 0; i < 8; ++i) s.push_back(printable(id[i]) ? id[i] : '.');
        while (!s.empty() && (s.back() == '.' || s.back() == ' ')) s.pop_back();
        if (!s.empty()) return "Unknown (" + s + ")";
    }
    return "Unknown (" + hex_encode(ByteSpan(reinterpret_cast<const u8*>(id), 8)) + ")";
}

// Mainline style: "M7-4-0--", "M4-20-8-", "Q1-10-0-". Returns "" when not matching.
std::string mainline(const char* id) {
    const char* name = id[0] == 'M' ? "Mainline" : id[0] == 'Q' ? "Queen Bee" : nullptr;
    if (!name) return {};
    int parts[3];
    size_t pos = 1;
    for (int k = 0; k < 3; ++k) {
        size_t start = pos;
        int v = 0;
        while (pos < 8 && is_digit(id[pos]) && pos - start < 3) v = v * 10 + (id[pos++] - '0');
        if (pos == start || pos >= 8 || id[pos] != '-') return {};
        parts[k] = v;
        ++pos;
    }
    return std::format("{} {}.{}.{}", name, parts[0], parts[1], parts[2]);
}

// Shadow style: "T03I-----": client letter, up to five version chars, '-' padded.
std::string shadow(const char* id) {
    const char* name = nullptr;
    switch (id[0]) {
        case 'A': name = "ABC"; break;
        case 'O': name = "Osprey Permaseed"; break;
        case 'Q': name = "BTQueue"; break;
        case 'R': name = "Tribler"; break;
        case 'S': name = "Shadow"; break;
        case 'T': name = "BitTornado"; break;
        case 'U': name = "UPnP NAT Bit Torrent"; break;
        default: return {};
    }
    // Need at least "---" after the version and the version chars before it.
    size_t end = 1;
    while (end < 6 && (is_alnum(id[end]) || id[end] == '.')) ++end;
    if (end == 1 || id[end] != '-' || id[end + 1] != '-' || id[end + 2] != '-') return {};
    std::string v;
    for (size_t i = 1; i < end; ++i) {
        if (!v.empty()) v.push_back('.');
        v += id[i] == '.' ? std::string("62") : std::to_string(charint(id[i]));
    }
    return std::format("{} {}", name, v);
}

}  // namespace

std::string client_name(ByteSpan peer_id) {
    char id[21] = {};
    std::memcpy(id, peer_id.data(), std::min<size_t>(peer_id.size(), 20));

    // Azureus style: -XXvvvv-
    if (id[0] == '-' && id[7] == '-' && is_alnum(id[1]) && is_alnum(id[2])) {
        bool ver_ok = is_alnum(id[3]) && is_alnum(id[4]) && is_alnum(id[5]) && is_alnum(id[6]);
        for (const AzClient& c : kAzClients) {
            if (c.code[0] == id[1] && c.code[1] == id[2]) {
                if (!ver_ok) return c.name;
                if (c.fmt == Fmt::azureus) return std::format("{} {}", charint(id[3]) > 3 ? "Vuze" : "Azureus", az_version(c, id + 3));
                return std::format("{} {}", c.name, az_version(c, id + 3));
            }
        }
        return unknown_client(id);
    }
    // uTorrent family with a long version: the trailing dash becomes a digit
    // ("-UT3612B" = 3.6.12 beta).
    if (id[0] == '-' && is_alnum(id[7]) && is_digit(id[5]) && is_digit(id[6])) {
        for (const AzClient& c : kAzClients) {
            if (c.fmt == Fmt::utorrent && c.code[0] == id[1] && c.code[1] == id[2]) {
                std::string s = std::format("{} {}.{}.{}", c.name, charint(id[3]), charint(id[4]), strint(id + 5, 2));
                if (id[7] == 'B') s += " Beta";
                else if (id[7] == 'D') s += " Debug";
                else if (id[7] == 'X' || id[7] == 'Z') s += " Dev";
                return s;
            }
        }
    }
    // Other prefixes.
    if (std::memcmp(id, "TIX", 3) == 0) {
        int major = strint(id + 3, 2), minor = strint(id + 5, 2);
        if (major >= 0 && minor >= 0) return std::format("Tixati {}.{:02}", major, minor);
        return "Tixati";
    }
    if (std::memcmp(id, "A2-", 3) == 0) {  // aria2: A2-1-36-0-
        int parts[3] = {0, 0, 0};
        size_t pos = 3;
        int k = 0;
        for (; k < 3 && pos < 20; ++k) {
            size_t start = pos;
            int v = 0;
            while (pos < 20 && is_digit(id[pos]) && pos - start < 3) v = v * 10 + (id[pos++] - '0');
            if (pos == start || pos >= 20 || id[pos] != '-') break;
            parts[k] = v;
            ++pos;
        }
        if (k == 3) return std::format("aria2 {}.{}.{}", parts[0], parts[1], parts[2]);
        return "aria2";
    }
    if (std::memcmp(id, "exbc", 4) == 0 || std::memcmp(id, "FUTB", 4) == 0 || std::memcmp(id, "xUTB", 4) == 0) {
        const char* name = std::memcmp(id + 6, "LORD", 4) == 0 ? "BitLord" : "BitComet";
        return std::format("{} {}.{:02}", name, static_cast<u8>(id[4]), static_cast<u8>(id[5]));
    }
    if (std::memcmp(id, "XBT", 3) == 0 && is_digit(id[3]) && is_digit(id[4]) && is_digit(id[5])) {
        return std::format("XBT Client {}.{}.{}{}", id[3], id[4], id[5], id[6] == 'd' ? " (debug)" : "");
    }
    if (std::memcmp(id, "OP", 2) == 0 && is_digit(id[2]) && is_digit(id[3]) && is_digit(id[4]) && is_digit(id[5])) {
        return std::format("Opera (build {}{}{}{})", id[2], id[3], id[4], id[5]);
    }
    if (std::memcmp(id, "-ML", 3) == 0) {  // MLdonkey: -ML2.7.2-
        std::string v;
        for (size_t i = 3; i < 20 && id[i] != '-' && (is_digit(id[i]) || id[i] == '.'); ++i) v.push_back(id[i]);
        return v.empty() ? "MLdonkey" : "MLdonkey " + v;
    }
    if (std::memcmp(id, "-BOW", 4) == 0) return "Bits on Wheels";
    if (std::memcmp(id, "Plus", 4) == 0) return "Plus!";
    if (std::string s = mainline(id); !s.empty()) return s;
    if (std::string s = shadow(id); !s.empty()) return s;
    return unknown_client(id);
}

std::string client_name(const Hash20& peer_id) { return client_name(peer_id.span()); }

}  // namespace mn::wire
