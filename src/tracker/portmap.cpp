#include "tracker/portmap.hpp"

#include <algorithm>

#include "base/log.hpp"
#include "base/random.hpp"
#include "base/strings.hpp"
#include "base/url.hpp"
#include "tracker/upnp.hpp"

namespace mn::tracker {

const char* port_map_protocol_name(PortMapProtocol p) {
    switch (p) {
        case PortMapProtocol::pcp: return "PCP";
        case PortMapProtocol::natpmp: return "NAT-PMP";
        case PortMapProtocol::upnp: return "UPnP";
    }
    return "UPnP";
}

const char* port_map_state_name(PortMapState s) {
    switch (s) {
        case PortMapState::disabled: return "Off";
        case PortMapState::discovering: return "Searching";
        case PortMapState::mapped: return "Forwarded";
        case PortMapState::failed: return "Failed";
        case PortMapState::unsupported: return "No answer";
    }
    return "Off";
}

namespace {

struct Slot {
    MapTransport transport = MapTransport::tcp;
    u16 internal_port = 0;
    PortMapState state = PortMapState::discovering;
    u16 external_port = 0;
    u16 reported_port = 0;  // last external port announced through on_mapped
    std::string error;
    bool refused = false;   // the router answered with an error (vs. no answer)
    std::optional<TimePoint> expires;
    std::optional<TimePoint> renew_at;
    // PCP / NAT-PMP
    natpmp::Nonce nonce{};
    int attempts = 0;
    TimePoint resend_at{};
    bool in_flight = false;
    bool deleting = false;
    // UPnP
    u16 try_external = 0;
    int conflict_retries = 0;
    bool tried_any = false;
};

const char* proto_text(MapTransport t) { return t == MapTransport::tcp ? "TCP" : "UDP"; }

std::string describe_transport_error(const Error& e) {
    switch (e.code) {
        case Errc::timed_out: return "timed out";
        case Errc::connection_refused: return "connection refused";
        case Errc::host_unreachable: return "host unreachable";
        case Errc::network_unreachable: return "network unreachable";
        default: return e.message();
    }
}

}  // namespace

struct PortMapper::Impl {
    enum class PmpPhase : u8 { off, pcp, natpmp, ready, failed };
    enum class UpPhase : u8 { off, searching, selecting, mapping, mapped, failed };
    enum class Op : u8 { none, get_ip, add, add_any };

    struct Pmp {
        PmpPhase phase = PmpPhase::off;
        bool use_pcp = true;
        IpAddress gateway, local;
        std::vector<Slot> slots;
        PortMapState pcp_state = PortMapState::disabled;
        PortMapState natpmp_state = PortMapState::disabled;
        std::string pcp_error, natpmp_error;
        bool addr_in_flight = false;
        int addr_attempts = 0;
        TimePoint addr_resend_at{};
        std::optional<IpAddress> external_ip;
        bool has_epoch = false;
        u32 epoch = 0;
        TimePoint epoch_at{};
        std::optional<TimePoint> retry_at;
        bool any_response = false;
    };

    struct Device {
        std::string location;
        IpAddress ip;
        u64 http_id = 0;
        bool done = false;
        std::optional<upnp::DeviceDescription> desc;
        std::string error;
        bool usable() const { return desc && !desc->services.empty(); }
    };

    struct Upnp {
        UpPhase phase = UpPhase::off;
        PortMapState state = PortMapState::disabled;
        std::string error;
        TimePoint search_deadline{};
        TimePoint next_msearch{};
        int msearch_sent = 0;
        bool any_reply = false;
        std::vector<Device> devices;
        int chosen = -1;
        size_t service = 0;
        bool service_confirmed = false;
        std::optional<IpAddress> external_ip;
        IpAddress local;
        std::vector<Slot> slots;
        size_t cur = 0;
        u32 lease = 0;
        Op op = Op::none;
        u64 soap_id = 0;
        std::optional<TimePoint> refresh_at, retry_at;
    };

    Impl(PortMapper& s, PortMapIo& i, PortMapConfig c) : self(s), io(i), cfg(std::move(c)) {
        if (cfg.pmp_attempts < 1) cfg.pmp_attempts = 1;
        if (cfg.ssdp_sends < 1) cfg.ssdp_sends = 1;
        if (cfg.pmp_initial_timeout < Millis(10)) cfg.pmp_initial_timeout = Millis(10);
    }

    PortMapper& self;
    PortMapIo& io;
    PortMapConfig cfg;
    std::shared_ptr<int> alive = std::make_shared<int>(0);
    bool running = false;
    bool stopping = false;
    TimePoint stop_deadline{};
    u16 tcp_port = 0, udp_port = 0;
    std::optional<IpAddress> gateway;
    std::optional<IpAddress> reported_ip;
    u64 up_gen = 0;
    Pmp pmp;
    Upnp up;
    std::vector<u64> delete_ids;  // outstanding UPnP DeletePortMapping requests

    // Pending notifications (delivered by flush()).
    bool dirty = false;
    bool stopped_notify = false;
    std::vector<IpAddress> ip_events;
    struct MapEvent {
        MapTransport transport;
        u16 internal_port, external_port;
    };
    std::vector<MapEvent> map_events;

    // ------------------------------------------------------------------ common

    std::vector<Slot> make_slots() const {
        std::vector<Slot> v;
        auto add = [&](MapTransport t, u16 p) {
            if (!p) return;
            Slot s;
            s.transport = t;
            s.internal_port = p;
            s.try_external = p;
            v.push_back(s);
        };
        add(MapTransport::tcp, tcp_port);
        add(MapTransport::udp, udp_port);
        return v;
    }

    void learned_external_ip(const IpAddress& ip) {
        IpAddress a = ip.unmapped();
        if (a.is_unspecified()) return;
        if (a.is_global() && (!reported_ip || *reported_ip != a)) {
            reported_ip = a;
            ip_events.push_back(a);
        }
        dirty = true;
    }

    void slot_mapped(Slot& s) {
        if (s.external_port != s.reported_port) {
            s.reported_port = s.external_port;
            map_events.push_back({s.transport, s.internal_port, s.external_port});
        }
        dirty = true;
    }

    void flush() {
        std::weak_ptr<int> w = alive;
        std::vector<IpAddress> ips = std::move(ip_events);
        ip_events.clear();
        std::vector<MapEvent> maps = std::move(map_events);
        map_events.clear();
        bool d = dirty;
        dirty = false;
        bool st = stopped_notify;
        stopped_notify = false;
        for (const auto& ip : ips) {
            if (self.on_external_ip) self.on_external_ip(ip);
            if (w.expired()) return;
        }
        for (const auto& m : maps) {
            if (self.on_mapped) self.on_mapped(m.transport, m.internal_port, m.external_port);
            if (w.expired()) return;
        }
        if (d && self.on_status_changed) {
            self.on_status_changed();
            if (w.expired()) return;
        }
        if (st && self.on_stopped) self.on_stopped();
    }

    // -------------------------------------------------------------- PCP / NAT-PMP

    bool pmp_speaking_pcp() const {
        return pmp.phase == PmpPhase::pcp || (pmp.phase != PmpPhase::natpmp && pmp.use_pcp);
    }

    void pmp_reset() {
        pmp = Pmp{};
        if (!cfg.enable_natpmp) return;
        pmp.pcp_state = PortMapState::disabled;
        pmp.natpmp_state = PortMapState::disabled;
    }

    void pmp_send(Slot& s, TimePoint now, bool del) {
        u16 suggested = del ? 0 : (s.external_port ? s.external_port : s.internal_port);
        u32 lifetime = del ? 0 : cfg.pmp_lifetime;
        Bytes pkt = pmp_speaking_pcp()
                        ? natpmp::build_pcp_map_request(s.transport, s.internal_port, suggested, lifetime, pmp.local,
                                                        s.nonce)
                        : natpmp::build_map_request(s.transport, s.internal_port, suggested, lifetime);
        Millis t = cfg.pmp_initial_timeout * (1 << std::min(s.attempts, 10));
        s.resend_at = now + t;
        ++s.attempts;
        s.in_flight = true;
        s.deleting = del;
        io.send_natpmp(Endpoint(pmp.gateway, natpmp::kServerPort), pkt);
    }

    void pmp_send_addr(TimePoint now) {
        Bytes pkt = natpmp::build_external_address_request();
        pmp.addr_resend_at = now + cfg.pmp_initial_timeout * (1 << std::min(pmp.addr_attempts, 10));
        ++pmp.addr_attempts;
        pmp.addr_in_flight = true;
        io.send_natpmp(Endpoint(pmp.gateway, natpmp::kServerPort), pkt);
    }

    void pmp_begin(TimePoint now) {
        pmp_reset();
        if (!cfg.enable_natpmp || !running) return;
        dirty = true;
        auto net = io.network();
        gateway = net.gateway ? std::optional<IpAddress>(net.gateway->unmapped()) : std::nullopt;
        if (!net.gateway || !net.local || !net.gateway->unmapped().is_v4() || !net.local->unmapped().is_v4()) {
            pmp.phase = PmpPhase::failed;
            pmp.pcp_state = pmp.natpmp_state = PortMapState::unsupported;
            pmp.pcp_error = pmp.natpmp_error = "No IPv4 default gateway found";
            pmp.retry_at = now + cfg.retry_interval;
            return;
        }
        pmp.gateway = net.gateway->unmapped();
        pmp.local = net.local->unmapped();
        pmp.slots = make_slots();
        if (pmp.slots.empty()) return;
        pmp.phase = PmpPhase::pcp;
        pmp.use_pcp = true;
        pmp.pcp_state = PortMapState::discovering;
        for (auto& s : pmp.slots) {
            random_bytes(MutByteSpan(s.nonce.data(), s.nonce.size()));
            pmp_send(s, now, false);
        }
    }

    void pmp_start_natpmp(TimePoint now, std::string pcp_reason) {
        pmp.pcp_state = PortMapState::unsupported;
        pmp.pcp_error = std::move(pcp_reason);
        pmp.phase = PmpPhase::natpmp;
        pmp.use_pcp = false;
        pmp.natpmp_state = PortMapState::discovering;
        pmp.natpmp_error.clear();
        pmp.any_response = false;
        pmp.addr_attempts = 0;
        pmp_send_addr(now);
        for (auto& s : pmp.slots) {
            Slot fresh;
            fresh.transport = s.transport;
            fresh.internal_port = s.internal_port;
            fresh.reported_port = s.reported_port;
            s = fresh;
            pmp_send(s, now, false);
        }
        dirty = true;
    }

    void pmp_epoch(u32 epoch, TimePoint now) {
        if (pmp.has_epoch) {
            i64 elapsed = std::chrono::duration_cast<Seconds>(now - pmp.epoch_at).count();
            i64 expected = static_cast<i64>(pmp.epoch) + elapsed * 7 / 8;
            if (static_cast<i64>(epoch) + 2 < expected) {
                MN_INFO("portmap", "router epoch went back ({} < {}): it rebooted, re-mapping", epoch, expected);
                for (auto& s : pmp.slots)
                    if (s.state == PortMapState::mapped && !s.in_flight) s.renew_at = now;
            }
        }
        pmp.epoch = epoch;
        pmp.epoch_at = now;
        pmp.has_epoch = true;
    }

    void pmp_slot_result(Slot& s, bool ok, u16 ext_port, u32 lifetime, const std::string& err, TimePoint now) {
        s.in_flight = false;
        dirty = true;
        if (s.deleting) {
            s.deleting = false;
            s.state = PortMapState::disabled;
            s.external_port = 0;
            s.expires.reset();
            s.renew_at.reset();
            return;
        }
        if (ok && lifetime > 0 && ext_port != 0) {
            s.state = PortMapState::mapped;
            s.error.clear();
            s.refused = false;
            s.external_port = ext_port;
            s.expires = now + Seconds(lifetime);
            s.renew_at = now + Seconds(std::max<u32>(lifetime / 2, 30));
            slot_mapped(s);
            return;
        }
        s.state = PortMapState::failed;
        s.refused = true;
        s.error = ok ? "the router granted no usable mapping" : err;
    }

    PortMapState& pmp_state_ref() { return pmp_speaking_pcp() ? pmp.pcp_state : pmp.natpmp_state; }
    std::string& pmp_error_ref() { return pmp_speaking_pcp() ? pmp.pcp_error : pmp.natpmp_error; }

    void pmp_check_phase(TimePoint now) {
        if (pmp.phase != PmpPhase::pcp && pmp.phase != PmpPhase::natpmp) return;
        for (const auto& s : pmp.slots)
            if (s.in_flight) return;
        const bool is_pcp = pmp.phase == PmpPhase::pcp;
        PortMapState& st = is_pcp ? pmp.pcp_state : pmp.natpmp_state;
        std::string& err = is_pcp ? pmp.pcp_error : pmp.natpmp_error;
        const Slot* failed_slot = nullptr;
        bool any_mapped = false;
        for (const auto& s : pmp.slots) {
            if (s.state == PortMapState::mapped) any_mapped = true;
            else if (!failed_slot && !s.error.empty()) failed_slot = &s;
        }
        dirty = true;
        if (any_mapped) {
            pmp.phase = PmpPhase::ready;
            st = PortMapState::mapped;
            err = failed_slot ? std::string(proto_text(failed_slot->transport)) + " not forwarded: " + failed_slot->error
                              : std::string();
            if (is_pcp) {
                pmp.natpmp_state = PortMapState::disabled;
                pmp.natpmp_error = "Not needed: the router supports PCP";
            }
            return;
        }
        if (is_pcp && !pmp.any_response) {
            pmp_start_natpmp(now, "No answer to PCP");
            return;
        }
        pmp.phase = PmpPhase::failed;
        pmp.retry_at = now + cfg.retry_interval;
        if (!pmp.any_response) {
            st = PortMapState::unsupported;
            err = "No answer to NAT-PMP";
            return;
        }
        st = PortMapState::failed;
        err = failed_slot ? (failed_slot->refused ? "Router refused mapping: " : "") + failed_slot->error
                          : "Router refused mapping";
        if (is_pcp) pmp.natpmp_state = PortMapState::disabled;
    }

    void pmp_tick(TimePoint now) {
        if (pmp.phase == PmpPhase::off) return;
        if (pmp.phase == PmpPhase::failed) {
            if (running && !stopping && pmp.retry_at && now >= *pmp.retry_at) pmp_begin(now);
            return;
        }
        if (pmp.addr_in_flight && now >= pmp.addr_resend_at) {
            if (pmp.addr_attempts < cfg.pmp_attempts)
                pmp_send_addr(now);
            else
                pmp.addr_in_flight = false;
        }
        for (auto& s : pmp.slots) {
            if (!s.in_flight || now < s.resend_at) continue;
            if (s.attempts < cfg.pmp_attempts) {
                pmp_send(s, now, s.deleting);
                continue;
            }
            s.in_flight = false;
            dirty = true;
            if (s.deleting) {
                s.deleting = false;
                s.state = PortMapState::disabled;
                continue;
            }
            if (pmp.phase == PmpPhase::ready) {
                // A renewal went unanswered: keep the mapping until it expires.
                if (s.expires && now >= *s.expires) {
                    s.state = PortMapState::failed;
                    s.refused = false;
                    s.error = "the router stopped answering";
                } else {
                    s.renew_at = now + Seconds(60);
                }
            } else if (!s.refused) {
                s.error = "no answer from the router";
            }
        }
        pmp_check_phase(now);
        if (pmp.phase != PmpPhase::ready || stopping) return;
        bool any_alive = false;
        for (auto& s : pmp.slots) {
            if (s.state == PortMapState::mapped && s.expires && now >= *s.expires && !s.in_flight) {
                s.state = PortMapState::failed;
                s.refused = false;
                s.error = "the mapping expired";
                dirty = true;
            }
            if (s.state == PortMapState::mapped && s.renew_at && now >= *s.renew_at && !s.in_flight) {
                s.attempts = 0;
                s.renew_at.reset();
                pmp_send(s, now, false);
            }
            if (s.state == PortMapState::mapped || s.in_flight) any_alive = true;
        }
        if (!any_alive) {
            pmp.phase = PmpPhase::failed;
            pmp_state_ref() = PortMapState::failed;
            pmp_error_ref() = "The router stopped answering";
            pmp.retry_at = now + cfg.retry_interval;
            dirty = true;
        }
    }

    bool pmp_packet(const Endpoint& from, ByteSpan data, TimePoint now) {
        if (pmp.phase == PmpPhase::off) return false;
        if (from.addr.unmapped() != pmp.gateway || from.port != natpmp::kServerPort) return false;
        if (data.empty()) return true;
        if (data[0] == 0) {
            if (pmp.phase == PmpPhase::pcp && natpmp::is_natpmp_version_rejection(data)) {
                pmp_start_natpmp(now, "The router only supports NAT-PMP");
                return true;
            }
            if (pmp_speaking_pcp()) return true;
            auto r = natpmp::parse_natpmp_response(data);
            if (!r) return true;
            pmp_epoch(r->epoch, now);
            if (r->is_address()) {
                pmp.addr_in_flight = false;
                pmp.any_response = true;
                if (r->result == natpmp::natpmp_success) {
                    pmp.external_ip = r->external_ip;
                    learned_external_ip(r->external_ip);
                }
                dirty = true;
                return true;
            }
            if (!r->is_map()) return true;
            Slot* slot = nullptr;
            for (auto& s : pmp.slots) {
                if (s.in_flight && s.transport == r->transport() &&
                    (s.internal_port == r->internal_port || r->internal_port == 0)) {
                    slot = &s;
                    break;
                }
            }
            if (!slot) return true;
            pmp.any_response = true;
            pmp_slot_result(*slot, r->result == natpmp::natpmp_success, r->external_port, r->lifetime,
                            natpmp::natpmp_result_text(r->result), now);
            pmp_check_phase(now);
            check_stop_done(now);
            return true;
        }
        if (data[0] == natpmp::kPcpVersion) {
            if (!pmp_speaking_pcp()) return true;
            auto r = natpmp::parse_pcp_response(data);
            if (!r) return true;
            pmp_epoch(r->epoch, now);
            if (r->result == natpmp::pcp_unsupp_version && pmp.phase == PmpPhase::pcp) {
                pmp_start_natpmp(now, "The router does not support PCP version 2");
                return true;
            }
            if (!r->has_map) return true;
            Slot* slot = nullptr;
            for (auto& s : pmp.slots) {
                u8 proto = s.transport == MapTransport::tcp ? 6 : 17;
                if (s.in_flight && s.nonce == r->nonce && proto == r->protocol && s.internal_port == r->internal_port) {
                    slot = &s;
                    break;
                }
            }
            if (!slot) return true;
            pmp.any_response = true;
            bool ok = r->result == natpmp::pcp_success;
            if (ok && !slot->deleting && !r->external_ip.is_unspecified()) {
                pmp.external_ip = r->external_ip;
                learned_external_ip(r->external_ip);
            }
            pmp_slot_result(*slot, ok, r->external_port, r->lifetime, natpmp::pcp_result_text(r->result), now);
            pmp_check_phase(now);
            check_stop_done(now);
            return true;
        }
        return true;  // from the gateway's PCP port, but a version we do not speak
    }

    // --------------------------------------------------------------------- UPnP

    void up_cancel_requests() {
        if (up.soap_id) io.cancel_http(up.soap_id);
        up.soap_id = 0;
        for (auto& d : up.devices) {
            if (d.http_id && !d.done) io.cancel_http(d.http_id);
            d.http_id = 0;
        }
    }

    void up_begin(TimePoint now) {
        up_cancel_requests();
        ++up_gen;
        up = Upnp{};
        if (!cfg.enable_upnp || !running) return;
        dirty = true;
        up.slots = make_slots();
        up.lease = cfg.upnp_lease;
        if (up.slots.empty()) return;
        auto net = io.network();
        gateway = net.gateway ? std::optional<IpAddress>(net.gateway->unmapped()) : std::nullopt;
        if (!net.local) {
            up.phase = UpPhase::failed;
            up.state = PortMapState::unsupported;
            up.error = "No IPv4 network connection";
            up.retry_at = now + cfg.retry_interval;
            return;
        }
        up.local = net.local->unmapped();
        up.phase = UpPhase::searching;
        up.state = PortMapState::discovering;
        up.search_deadline = now + cfg.ssdp_wait;
        up_send_msearch(now);
    }

    void up_send_msearch(TimePoint now) {
        for (std::string_view st : {upnp::kIgd1, upnp::kIgd2, upnp::kWanIp1}) {
            std::string m = upnp::build_msearch(st, 2);
            io.send_ssdp(upnp::ssdp_multicast(), as_bytes(m));
            if (gateway) io.send_ssdp(Endpoint(*gateway, 1900), as_bytes(m));
        }
        ++up.msearch_sent;
        up.next_msearch = now + cfg.ssdp_wait / cfg.ssdp_sends;
    }

    bool up_packet(const Endpoint& from, ByteSpan data, TimePoint now) {
        auto r = upnp::parse_ssdp_response(as_string_view(data));
        if (!r) return false;
        if (up.phase != UpPhase::searching) return true;
        up.any_reply = true;
        dirty = true;
        auto url = Url::parse(r->location);
        if (!url || url->scheme != "http") return true;
        auto ip = IpAddress::parse(url->host);
        if (!ip) return true;  // routers use their address, not a name
        IpAddress a = ip->unmapped();
        if (a != from.addr.unmapped() && a.is_global()) return true;  // points off the LAN: ignore
        for (const auto& d : up.devices)
            if (d.location == r->location) return true;
        if (up.devices.size() >= 8) return true;
        Device d;
        d.location = r->location;
        d.ip = a;
        up.devices.push_back(std::move(d));
        size_t idx = up.devices.size() - 1;
        PortMapIo::HttpRequest req;
        req.method = "GET";
        req.url = r->location;
        req.timeout = cfg.http_timeout;
        u64 gen = up_gen;
        std::weak_ptr<int> w = alive;
        up.devices[idx].http_id = io.http_request(req, [this, w, gen, idx](const Error& e, int status, std::string body) {
            if (w.expired()) return;
            up_on_description(gen, idx, e, status, body);
            flush();
        });
        (void)now;
        return true;
    }

    void up_on_description(u64 gen, size_t idx, const Error& err, int status, const std::string& body) {
        if (gen != up_gen || up.phase != UpPhase::searching || idx >= up.devices.size()) return;
        Device& d = up.devices[idx];
        d.done = true;
        d.http_id = 0;
        dirty = true;
        TimePoint now = io.now();
        if (err) {
            d.error = "Could not read the router's UPnP description (" + describe_transport_error(err) + ")";
        } else if (status != 200) {
            d.error = "The router's UPnP description request failed (HTTP " + std::to_string(status) + ")";
        } else if (auto desc = upnp::parse_description(body, d.location)) {
            if (desc->services.empty()) {
                std::string name = desc->friendly_name.empty() ? d.ip.to_string() : desc->friendly_name;
                d.error = "UPnP device \"" + name + "\" is not an internet gateway (no port-mapping service)";
            }
            d.desc = std::move(desc);
        } else {
            d.error = "The router's UPnP description is not valid XML";
        }
        if (d.usable() && gateway && d.ip == *gateway) {
            up_choose(idx, now);
            return;
        }
        up_check_search(now);
    }

    void up_check_search(TimePoint now) {
        if (up.phase != UpPhase::searching || now < up.search_deadline) return;
        bool pending = std::any_of(up.devices.begin(), up.devices.end(), [](const Device& d) { return !d.done; });
        if (pending && now < up.search_deadline + cfg.http_timeout + Millis(1000)) return;
        int best = -1;
        for (size_t i = 0; i < up.devices.size(); ++i) {
            if (!up.devices[i].usable()) continue;
            if (gateway && up.devices[i].ip == *gateway) {
                best = static_cast<int>(i);
                break;
            }
            if (best < 0) best = static_cast<int>(i);
        }
        if (best >= 0) {
            up_choose(static_cast<size_t>(best), now);
            return;
        }
        up_cancel_requests();
        up.phase = UpPhase::failed;
        up.state = PortMapState::unsupported;
        up.error = "No UPnP router answered";
        if (up.any_reply) {
            up.error = "No UPnP internet gateway found";
            for (const auto& d : up.devices)
                if (!d.error.empty()) {
                    up.error = d.error;
                    break;
                }
        }
        up.retry_at = now + cfg.retry_interval;
        dirty = true;
    }

    void up_choose(size_t idx, TimePoint now) {
        for (size_t i = 0; i < up.devices.size(); ++i) {
            Device& d = up.devices[i];
            if (i != idx && d.http_id && !d.done) {
                io.cancel_http(d.http_id);
                d.http_id = 0;
                d.done = true;
            }
        }
        up.chosen = static_cast<int>(idx);
        up.service = 0;
        const auto& desc = *up.devices[idx].desc;
        MN_INFO("portmap", "UPnP router: {} {} ({})", desc.friendly_name, desc.model_name,
                desc.services[0].control_url);
        up_get_ip(now);
    }

    const upnp::Service& up_service() const {
        return up.devices[static_cast<size_t>(up.chosen)].desc->services[up.service];
    }

    void up_soap(std::string_view action, const upnp::Args& args, Op op) {
        const upnp::Service& svc = up_service();
        PortMapIo::HttpRequest req;
        req.method = "POST";
        req.url = svc.control_url;
        req.headers = {{"Content-Type", "text/xml; charset=\"utf-8\""},
                       {"SOAPAction", upnp::soap_action_header(svc.service_type, action)}};
        req.body = upnp::build_soap_request(svc.service_type, action, args);
        req.timeout = cfg.http_timeout;
        up.op = op;
        u64 gen = up_gen;
        std::weak_ptr<int> w = alive;
        up.soap_id = io.http_request(req, [this, w, gen](const Error& e, int status, std::string body) {
            if (w.expired() || gen != up_gen) return;
            up.soap_id = 0;
            up_on_soap(e, status, body);
            flush();
        });
    }

    void up_get_ip(TimePoint now) {
        (void)now;
        up.phase = UpPhase::selecting;
        dirty = true;
        up_soap("GetExternalIPAddress", {}, Op::get_ip);
    }

    void up_start_mapping(TimePoint now) {
        up.phase = UpPhase::mapping;
        up.cur = 0;
        for (auto& s : up.slots) {
            s.conflict_retries = 0;
            s.tried_any = false;
            s.try_external = s.external_port ? s.external_port : s.internal_port;
        }
        up_continue(now);
    }

    upnp::Args add_args(const Slot& s) const {
        return {{"NewRemoteHost", ""},
                {"NewExternalPort", std::to_string(s.try_external)},
                {"NewProtocol", proto_text(s.transport)},
                {"NewInternalPort", std::to_string(s.internal_port)},
                {"NewInternalClient", up.local.to_string()},
                {"NewEnabled", "1"},
                {"NewPortMappingDescription", cfg.description + " " + proto_text(s.transport)},
                {"NewLeaseDuration", std::to_string(up.lease)}};
    }

    void up_continue(TimePoint now) {
        if (up.cur < up.slots.size()) {
            up_soap("AddPortMapping", add_args(up.slots[up.cur]), Op::add);
            return;
        }
        up_finish(now);
    }

    void up_finish(TimePoint now) {
        dirty = true;
        const Slot* failed_slot = nullptr;
        bool any = false;
        for (const auto& s : up.slots) {
            if (s.state == PortMapState::mapped) any = true;
            else if (!failed_slot) failed_slot = &s;
        }
        auto slot_error = [&](const Slot& s) {
            return (s.refused ? std::string("Router refused mapping: ") : std::string()) + s.error;
        };
        if (any) {
            up.phase = UpPhase::mapped;
            up.state = PortMapState::mapped;
            up.error = failed_slot ? std::string(proto_text(failed_slot->transport)) + " not forwarded: " +
                                         slot_error(*failed_slot)
                                   : std::string();
            Seconds refresh = up.lease > 0 ? Seconds(std::max<u32>(60, up.lease * 3 / 4)) : cfg.upnp_refresh;
            up.refresh_at = now + refresh;
            return;
        }
        up.phase = UpPhase::failed;
        up.state = PortMapState::failed;
        up.error = failed_slot ? slot_error(*failed_slot) : "Router refused mapping";
        up.retry_at = now + cfg.retry_interval;
    }

    void up_on_soap(const Error& err, int status, const std::string& body) {
        TimePoint now = io.now();
        std::optional<upnp::SoapResult> res;
        if (!err) res = upnp::parse_soap_response(body);
        bool fault = res && res->fault;
        bool ok = !err && status == 200 && !fault;
        int code = fault ? res->error_code : 0;
        dirty = true;

        if (up.op == Op::get_ip) {
            std::optional<IpAddress> ip;
            if (ok && res) {
                if (const std::string* v = res->get("NewExternalIPAddress")) ip = IpAddress::parse(trim(*v));
            }
            if (ip && !ip->is_unspecified()) {
                up.external_ip = ip->unmapped();
                learned_external_ip(*up.external_ip);
                up_start_mapping(now);
                return;
            }
            // An idle WANIPConnection next to the active WANPPPConnection (or the
            // reverse) reports no address: try the router's other services.
            const auto& services = up.devices[static_cast<size_t>(up.chosen)].desc->services;
            if (!up.service_confirmed && up.service + 1 < services.size()) {
                ++up.service;
                up_get_ip(now);
                return;
            }
            if (!up.service_confirmed) up.service = 0;
            up_start_mapping(now);
            return;
        }
        if (up.op != Op::add && up.op != Op::add_any) return;
        if (up.cur >= up.slots.size()) return;
        Slot& s = up.slots[up.cur];
        if (ok) {
            u16 ext = s.try_external;
            if (up.op == Op::add_any && res) {
                if (const std::string* v = res->get("NewReservedPort")) {
                    if (auto p = parse_uint(*v); p && *p > 0 && *p < 65536) ext = static_cast<u16>(*p);
                }
            }
            s.state = PortMapState::mapped;
            s.error.clear();
            s.refused = false;
            s.external_port = ext;
            s.expires = up.lease ? std::optional<TimePoint>(now + Seconds(up.lease)) : std::nullopt;
            up.service_confirmed = true;
            slot_mapped(s);
            ++up.cur;
            up_continue(now);
            return;
        }
        if (code == 725 && up.lease != 0) {  // OnlyPermanentLeasesSupported
            up.lease = 0;
            up_soap("AddPortMapping", add_args(s), Op::add);
            return;
        }
        if (code == 718) {  // ConflictInMappingEntry: someone else has this external port
            bool v2 = iequals(up_service().service_type, upnp::kWanIp2);
            if (v2 && !s.tried_any) {
                s.tried_any = true;
                up_soap("AddAnyPortMapping", add_args(s), Op::add_any);
                return;
            }
            if (s.conflict_retries < 2) {
                ++s.conflict_retries;
                s.try_external = static_cast<u16>(random_range(10000, 65000));
                up_soap("AddPortMapping", add_args(s), Op::add);
                return;
            }
        }
        if (code == 724 && s.try_external != s.internal_port) {  // SamePortValuesRequired
            s.try_external = s.internal_port;
            up_soap("AddPortMapping", add_args(s), Op::add);
            return;
        }
        s.state = PortMapState::failed;
        if (err) {
            s.refused = false;
            s.error = "Could not reach the router (" + describe_transport_error(err) + ")";
        } else if (fault) {
            s.refused = true;
            s.error = upnp::error_text(code, res->error_description);
        } else {
            s.refused = true;
            s.error = "HTTP " + std::to_string(status);
        }
        ++up.cur;
        up_continue(now);
    }

    void up_tick(TimePoint now) {
        switch (up.phase) {
            case UpPhase::searching:
                if (now >= up.next_msearch && up.msearch_sent < cfg.ssdp_sends) up_send_msearch(now);
                up_check_search(now);
                break;
            case UpPhase::mapped:
                if (running && !stopping && up.refresh_at && now >= *up.refresh_at) {
                    up.refresh_at.reset();
                    up_get_ip(now);
                }
                break;
            case UpPhase::failed:
                if (running && !stopping && up.retry_at && now >= *up.retry_at) up_begin(now);
                break;
            default: break;
        }
    }

    void up_send_deletes(const std::vector<Slot>& slots) {
        if (up.chosen < 0) return;
        for (const auto& s : slots) {
            if (s.state != PortMapState::mapped) continue;
            const upnp::Service& svc = up_service();
            PortMapIo::HttpRequest req;
            req.method = "POST";
            req.url = svc.control_url;
            req.headers = {{"Content-Type", "text/xml; charset=\"utf-8\""},
                           {"SOAPAction", upnp::soap_action_header(svc.service_type, "DeletePortMapping")}};
            req.body = upnp::build_soap_request(svc.service_type, "DeletePortMapping",
                                                {{"NewRemoteHost", ""},
                                                 {"NewExternalPort", std::to_string(s.external_port)},
                                                 {"NewProtocol", proto_text(s.transport)}});
            req.timeout = cfg.stop_timeout;
            std::weak_ptr<int> w = alive;
            auto id_holder = std::make_shared<u64>(0);
            u64 id = io.http_request(req, [this, w, id_holder](const Error&, int, std::string) {
                if (w.expired()) return;
                delete_ids.erase(std::remove(delete_ids.begin(), delete_ids.end(), *id_holder), delete_ids.end());
                check_stop_done(io.now());
                flush();
            });
            *id_holder = id;
            delete_ids.push_back(id);
        }
    }

    // ------------------------------------------------------------------- control

    void check_stop_done(TimePoint now) {
        if (!stopping) return;
        bool pmp_busy = std::any_of(pmp.slots.begin(), pmp.slots.end(),
                                    [](const Slot& s) { return s.in_flight && s.deleting; });
        if ((pmp_busy || !delete_ids.empty()) && now < stop_deadline) return;
        for (u64 id : delete_ids) io.cancel_http(id);
        delete_ids.clear();
        stopping = false;
        pmp_reset();
        up_cancel_requests();
        ++up_gen;
        up = Upnp{};
        stopped_notify = true;
        dirty = true;
    }

    void start(TimePoint now) {
        if (running) return;
        if (stopping) {
            for (u64 id : delete_ids) io.cancel_http(id);
            delete_ids.clear();
            stopping = false;
        }
        running = true;
        pmp_begin(now);
        up_begin(now);
        dirty = true;
    }

    void stop(TimePoint now) {
        if (!running) return;
        running = false;
        stopping = true;
        stop_deadline = now + cfg.stop_timeout;
        pmp.addr_in_flight = false;
        bool pmp_ready = pmp.phase == PmpPhase::ready;
        for (auto& s : pmp.slots) {
            if (pmp_ready && s.state == PortMapState::mapped) {
                s.attempts = std::max(0, cfg.pmp_attempts - 2);  // a couple of tries, no more
                pmp_send(s, now, true);
            } else {
                s.in_flight = false;
            }
        }
        if (up.soap_id) io.cancel_http(up.soap_id);
        up.soap_id = 0;
        up_send_deletes(up.slots);
        dirty = true;
        check_stop_done(now);
    }

    void set_ports(u16 tcp, u16 udp, TimePoint now) {
        if (tcp == tcp_port && udp == udp_port) return;
        // Best-effort removal of the old mappings.
        if (pmp.phase == PmpPhase::ready) {
            for (auto& s : pmp.slots) {
                if (s.state != PortMapState::mapped) continue;
                Bytes pkt = pmp.use_pcp ? natpmp::build_pcp_map_request(s.transport, s.internal_port, 0, 0, pmp.local,
                                                                         s.nonce)
                                        : natpmp::build_map_request(s.transport, s.internal_port, 0, 0);
                io.send_natpmp(Endpoint(pmp.gateway, natpmp::kServerPort), pkt);
            }
        }
        if (running && !stopping) {
            if (up.soap_id) io.cancel_http(up.soap_id);
            up.soap_id = 0;
            up_send_deletes(up.slots);
        }
        tcp_port = tcp;
        udp_port = udp;
        dirty = true;
        if (!running || stopping) return;
        pmp_begin(now);
        if (up.chosen >= 0 && (up.phase == UpPhase::mapped || up.phase == UpPhase::mapping ||
                               up.phase == UpPhase::selecting)) {
            up.slots = make_slots();
            if (up.slots.empty()) {
                up.phase = UpPhase::off;
                up.state = PortMapState::disabled;
                return;
            }
            up_start_mapping(now);
        } else if (up.phase == UpPhase::searching) {
            up.slots = make_slots();
        } else {
            up_begin(now);
        }
    }

    void network_changed(TimePoint now) {
        if (!running) return;
        MN_INFO("portmap", "network changed: rediscovering the router");
        pmp_begin(now);
        up_begin(now);
        dirty = true;
    }

    // ------------------------------------------------------------------- status

    static void fill_mappings(PortMapProtocolStatus& ps, const std::vector<Slot>& slots) {
        for (const auto& s : slots) {
            PortMappingStatus m;
            m.transport = s.transport;
            m.internal_port = s.internal_port;
            m.external_port = s.state == PortMapState::mapped ? s.external_port : 0;
            m.state = s.state;
            m.error = s.error;
            m.expires = s.expires;
            ps.mappings.push_back(m);
            if (!ps.external_port && m.state == PortMapState::mapped) ps.external_port = m.external_port;
        }
    }

    PortMapStatus status() const {
        PortMapStatus st;
        st.gateway = gateway;
        st.pcp.protocol = PortMapProtocol::pcp;
        st.natpmp.protocol = PortMapProtocol::natpmp;
        st.upnp.protocol = PortMapProtocol::upnp;

        if (cfg.enable_natpmp && pmp.phase != PmpPhase::off) {
            st.pcp.state = pmp.pcp_state;
            st.pcp.error = pmp.pcp_error;
            st.natpmp.state = pmp.natpmp_state;
            st.natpmp.error = pmp.natpmp_error;
            PortMapProtocolStatus& active = pmp_speaking_pcp() ? st.pcp : st.natpmp;
            fill_mappings(active, pmp.slots);
            active.external_ip = pmp.external_ip;
        }
        if (cfg.enable_upnp && up.phase != UpPhase::off) {
            st.upnp.state = up.state;
            st.upnp.error = up.error;
            st.upnp.external_ip = up.external_ip;
            if (up.chosen >= 0) {
                const auto& d = *up.devices[static_cast<size_t>(up.chosen)].desc;
                st.upnp.router_name = d.friendly_name;
                st.upnp.router_model = d.model_name;
                if (!d.model_number.empty() && d.model_number != d.model_name)
                    st.upnp.router_model += (st.upnp.router_model.empty() ? "" : " ") + d.model_number;
                st.upnp.router_manufacturer = d.manufacturer;
                st.upnp.service = up_service().service_type;
            }
            if (up.phase == UpPhase::selecting || up.phase == UpPhase::mapping || up.phase == UpPhase::mapped ||
                up.phase == UpPhase::failed)
                fill_mappings(st.upnp, up.slots);
        }

        const PortMapProtocolStatus* winner = nullptr;
        for (const PortMapProtocolStatus* p : {&st.upnp, &st.pcp, &st.natpmp}) {
            if (p->state == PortMapState::mapped && !winner) winner = p;
        }
        st.any_mapped = winner != nullptr;
        const PortMapProtocolStatus* order[] = {winner, &st.upnp, &st.pcp, &st.natpmp};
        for (const PortMapProtocolStatus* p : order) {
            if (p && p->external_ip && !p->external_ip->is_unspecified()) {
                st.external_ip = p->external_ip;
                break;
            }
        }
        st.external_ip_private = st.external_ip && !st.external_ip->is_global();
        st.summary = summary(st, winner);
        return st;
    }

    std::string summary(const PortMapStatus& st, const PortMapProtocolStatus* winner) const {
        if (!cfg.enable_natpmp && !cfg.enable_upnp) return "Port forwarding is turned off";
        if (!running) return stopping ? "Removing port forwarding..." : "Port forwarding is not running";
        if (!tcp_port && !udp_port) return "No ports to forward";
        u16 port = tcp_port ? tcp_port : udp_port;
        if (winner) {
            std::string how;
            if (winner->protocol == PortMapProtocol::upnp) {
                std::string name = !winner->router_name.empty() ? winner->router_name
                                   : !winner->router_model.empty() ? winner->router_model
                                                                   : std::string("the router");
                how = "UPnP on " + name;
            } else {
                how = port_map_protocol_name(winner->protocol);
            }
            std::string s = "Port " + std::to_string(port) + " forwarded via " + how;
            if (winner->external_port && winner->external_port != port)
                s += " (external port " + std::to_string(winner->external_port) + ")";
            if (st.external_ip_private)
                s += ", but the router's internet address " + st.external_ip->to_string() +
                     " is private (double NAT or carrier-grade NAT), so peers on the internet still cannot "
                     "connect in";
            return s;
        }
        auto any_state = [&](PortMapState s) {
            return st.upnp.state == s || st.pcp.state == s || st.natpmp.state == s;
        };
        if (any_state(PortMapState::discovering)) return "Looking for a router that supports UPnP, NAT-PMP or PCP...";
        for (const PortMapProtocolStatus* p : {&st.upnp, &st.pcp, &st.natpmp})
            if (p->state == PortMapState::failed && !p->error.empty()) return p->error;
        if (!gateway) return "No router found (no IPv4 default gateway)";
        if (st.upnp.state == PortMapState::unsupported && !st.upnp.error.empty() &&
            st.upnp.error != "No UPnP router answered")
            return st.upnp.error + "; no answer to NAT-PMP or PCP either";
        return "No router answered UPnP, NAT-PMP or PCP";
    }

    std::optional<TimePoint> next_wakeup() const {
        std::optional<TimePoint> best;
        auto consider = [&](std::optional<TimePoint> t) {
            if (t && (!best || *t < *best)) best = t;
        };
        if (dirty || stopped_notify) consider(TimePoint::min());
        if (stopping) consider(stop_deadline);
        if (pmp.addr_in_flight) consider(pmp.addr_resend_at);
        for (const auto& s : pmp.slots) {
            if (s.in_flight) consider(s.resend_at);
            consider(s.renew_at);
            consider(s.expires);
        }
        if (pmp.phase == PmpPhase::failed) consider(pmp.retry_at);
        if (up.phase == UpPhase::searching) {
            consider(up.msearch_sent < cfg.ssdp_sends ? up.next_msearch : up.search_deadline);
            consider(up.search_deadline + cfg.http_timeout + Millis(1000));
        }
        if (up.phase == UpPhase::mapped) consider(up.refresh_at);
        if (up.phase == UpPhase::failed) consider(up.retry_at);
        return best;
    }
};

// ---------------------------------------------------------------------------

PortMapper::PortMapper(PortMapIo& io, PortMapConfig cfg) : impl_(std::make_unique<Impl>(*this, io, std::move(cfg))) {}

PortMapper::~PortMapper() {
    impl_->up_cancel_requests();
    for (u64 id : impl_->delete_ids) impl_->io.cancel_http(id);
    impl_->delete_ids.clear();
    impl_->alive.reset();
}

void PortMapper::set_ports(u16 tcp_port, u16 udp_port, TimePoint now) { impl_->set_ports(tcp_port, udp_port, now); }
void PortMapper::start(TimePoint now) { impl_->start(now); }
void PortMapper::stop(TimePoint now) { impl_->stop(now); }
void PortMapper::network_changed(TimePoint now) { impl_->network_changed(now); }

void PortMapper::tick(TimePoint now) {
    impl_->pmp_tick(now);
    impl_->up_tick(now);
    impl_->check_stop_done(now);
    impl_->flush();
}

bool PortMapper::on_natpmp_packet(const Endpoint& from, ByteSpan data, TimePoint now) {
    bool consumed = impl_->pmp_packet(from, data, now);
    if (consumed) impl_->flush();
    return consumed;
}

bool PortMapper::on_ssdp_packet(const Endpoint& from, ByteSpan data, TimePoint now) {
    bool consumed = impl_->up_packet(from, data, now);
    if (consumed) impl_->flush();
    return consumed;
}

PortMapStatus PortMapper::status() const { return impl_->status(); }
bool PortMapper::running() const { return impl_->running; }
bool PortMapper::stopping() const { return impl_->stopping; }
std::optional<TimePoint> PortMapper::next_wakeup() const { return impl_->next_wakeup(); }

}  // namespace mn::tracker
