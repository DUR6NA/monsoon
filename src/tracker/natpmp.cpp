#include "tracker/natpmp.hpp"

#include "base/byte_io.hpp"

namespace mn::tracker::natpmp {

namespace {

u8 ip_protocol(Transport t) { return t == Transport::tcp ? 6 : 17; }

void write_ip16(ByteWriter& w, const IpAddress& ip) {
    if (ip.is_v4()) {
        w.zeros(10);
        w.u8_(0xff);
        w.u8_(0xff);
        w.bytes(ip.span());
    } else {
        w.bytes(ip.span());
    }
}

IpAddress read_ip16(ByteSpan b) {
    std::array<u8, 16> a{};
    for (size_t i = 0; i < 16; ++i) a[i] = b[i];
    return IpAddress::v6(a).unmapped();
}

}  // namespace

Bytes build_external_address_request() { return Bytes{0, 0}; }

Bytes build_map_request(Transport t, u16 internal_port, u16 suggested_external_port, u32 lifetime) {
    Bytes p;
    ByteWriter w(p);
    w.u8_(0);                                   // version
    w.u8_(t == Transport::udp ? 1 : 2);         // opcode
    w.u16_(0);                                  // reserved
    w.u16_(internal_port);
    w.u16_(suggested_external_port);
    w.u32_(lifetime);
    return p;
}

std::optional<NatPmpResponse> parse_natpmp_response(ByteSpan data) {
    if (data.size() < 8) return std::nullopt;
    ByteReader r(data);
    if (r.u8_() != 0) return std::nullopt;
    NatPmpResponse resp;
    resp.opcode = r.u8_();
    if (resp.opcode < 128) return std::nullopt;  // a request, not a response
    resp.result = r.u16_();
    resp.epoch = r.u32_();
    if (resp.opcode == 128) {
        if (resp.result == natpmp_success) {
            if (data.size() < 12) return std::nullopt;
            resp.external_ip = IpAddress::v4(r.u32_());
        }
        return resp;
    }
    if (resp.opcode == 129 || resp.opcode == 130) {
        if (data.size() < 16) {
            // Error responses are sometimes truncated; only success needs the body.
            if (resp.result == natpmp_success) return std::nullopt;
            return resp;
        }
        resp.internal_port = r.u16_();
        resp.external_port = r.u16_();
        resp.lifetime = r.u32_();
        return resp;
    }
    return resp;  // unknown opcode (e.g. reply to a PCP request): caller inspects result
}

std::string natpmp_result_text(u16 result) {
    switch (result) {
        case natpmp_success: return "success";
        case natpmp_unsupported_version: return "unsupported version";
        case natpmp_not_authorized: return "not authorized (port mapping disabled on the router)";
        case natpmp_network_failure: return "network failure (the router has no external address yet)";
        case natpmp_out_of_resources: return "out of resources (the router's mapping table is full)";
        case natpmp_unsupported_opcode: return "unsupported operation";
        default: return "error " + std::to_string(result);
    }
}

Bytes build_pcp_map_request(Transport t, u16 internal_port, u16 suggested_external_port, u32 lifetime,
                            const IpAddress& client_ip, const Nonce& nonce,
                            const std::optional<IpAddress>& suggested_external_ip) {
    Bytes p;
    p.reserve(60);
    ByteWriter w(p);
    // Common header (24 bytes).
    w.u8_(kPcpVersion);
    w.u8_(kPcpOpMap);  // R bit clear
    w.u16_(0);
    w.u32_(lifetime);
    write_ip16(w, client_ip.unmapped());
    // MAP payload (36 bytes).
    w.bytes(ByteSpan(nonce.data(), nonce.size()));
    w.u8_(ip_protocol(t));
    w.zeros(3);
    w.u16_(internal_port);
    w.u16_(suggested_external_port);
    if (suggested_external_ip) {
        write_ip16(w, suggested_external_ip->unmapped());
    } else if (client_ip.unmapped().is_v4()) {
        write_ip16(w, IpAddress::any_v4());  // ::ffff:0.0.0.0 = "any IPv4 address"
    } else {
        w.zeros(16);
    }
    return p;
}

std::optional<PcpResponse> parse_pcp_response(ByteSpan data) {
    if (data.size() < 24 || data.size() > 1100 || data.size() % 4 != 0) return std::nullopt;
    ByteReader r(data);
    PcpResponse resp;
    resp.version = r.u8_();
    u8 op = r.u8_();
    if (resp.version != kPcpVersion || !(op & 0x80)) return std::nullopt;
    resp.opcode = op & 0x7f;
    r.u8_();  // reserved
    resp.result = r.u8_();
    resp.lifetime = r.u32_();
    resp.epoch = r.u32_();
    r.skip(12);
    if (resp.opcode == kPcpOpMap && data.size() >= 60) {
        ByteSpan n = r.bytes(12);
        for (size_t i = 0; i < 12; ++i) resp.nonce[i] = n[i];
        resp.protocol = r.u8_();
        r.skip(3);
        resp.internal_port = r.u16_();
        resp.external_port = r.u16_();
        resp.external_ip = read_ip16(r.bytes(16));
        resp.has_map = r.ok();
    }
    return resp;
}

std::string pcp_result_text(u8 result) {
    switch (result) {
        case pcp_success: return "success";
        case pcp_unsupp_version: return "unsupported version";
        case pcp_not_authorized: return "not authorized (port mapping disabled on the router)";
        case pcp_malformed_request: return "malformed request";
        case pcp_unsupp_opcode: return "unsupported operation";
        case pcp_unsupp_option: return "unsupported option";
        case pcp_malformed_option: return "malformed option";
        case pcp_network_failure: return "network failure (the router has no external address yet)";
        case pcp_no_resources: return "no resources (the router's mapping table is full)";
        case pcp_unsupp_protocol: return "unsupported protocol";
        case pcp_user_ex_quota: return "mapping quota exceeded";
        case pcp_cannot_provide_external: return "cannot provide the requested external port";
        case pcp_address_mismatch: return "address mismatch (another NAT between us and the router?)";
        case pcp_excessive_remote_peers: return "excessive remote peers";
        default: return "error " + std::to_string(result);
    }
}

bool is_natpmp_version_rejection(ByteSpan data) {
    if (data.size() < 4 || data[0] != 0) return false;
    if (!(data[1] & 0x80)) return false;
    return load_be16(data.data() + 2) == natpmp_unsupported_version;
}

}  // namespace mn::tracker::natpmp
