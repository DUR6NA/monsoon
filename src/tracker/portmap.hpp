// Port mapping on the home router: PCP (RFC 6887) with fallback to NAT-PMP
// (RFC 6886), and UPnP IGD (WANIPConnection:1/:2, WANPPPConnection:1), run
// in parallel. Keeps mappings alive (renewal before expiry, periodic refresh,
// router-reboot detection via the NAT-PMP/PCP epoch) and deletes them on
// stop().
//
// No IO of its own: datagrams and HTTP go through a PortMapIo implemented by
// the engine; received datagrams are fed back with on_natpmp_packet() /
// on_ssdp_packet(); timers advance with tick(now).
//
// The status explains the outcome in plain language for the diagnostics
// screen: "Port 51413 forwarded via UPnP on FRITZ!Box 7590", "No router
// answered UPnP, NAT-PMP or PCP", "Router refused mapping: 718 conflict: the
// port is already forwarded to another device", and warns when the router's
// own internet address is private (double NAT / CGNAT).
//
// Callbacks fire from tick(), on_*_packet() and HTTP completions only, never
// from start()/stop()/set_ports()/network_changed(), and never after
// destruction.
#pragma once

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "base/endpoint.hpp"
#include "base/error.hpp"
#include "base/types.hpp"
#include "tracker/natpmp.hpp"

namespace mn::tracker {

using MapTransport = natpmp::Transport;

class PortMapIo {
public:
    virtual ~PortMapIo() = default;

    struct Network {
        std::optional<IpAddress> gateway;  // default IPv4 gateway
        std::optional<IpAddress> local;    // our IPv4 address on the gateway's interface
    };
    virtual Network network() = 0;

    // NAT-PMP / PCP: send `data` to gateway:5351 from a UDP socket bound to
    // Network::local. Replies (and the router's multicast announcements on
    // 224.0.0.1:5350, if the engine listens) go to PortMapper::on_natpmp_packet.
    virtual void send_natpmp(const Endpoint& to, ByteSpan data) = 0;
    // SSDP: send `data` to 239.255.255.250:1900 (multicast, TTL 2) or to a
    // unicast address, from a UDP socket whose replies go to
    // PortMapper::on_ssdp_packet.
    virtual void send_ssdp(const Endpoint& to, ByteSpan data) = 0;

    struct HttpRequest {
        std::string method;  // "GET" or "POST"
        std::string url;     // http://<router>/...
        std::vector<std::pair<std::string, std::string>> headers;  // e.g. SOAPAction, Content-Type
        std::string body;
        Millis timeout{5000};
    };
    // `status` is the HTTP status (UPnP faults come with 500 and a SOAP body).
    using HttpCallback = std::function<void(const Error& err, int status, std::string body)>;
    // Plain HTTP on the LAN: no proxy, no redirects, body capped (~256 KB),
    // Connection: close is fine. Contract: never invokes `cb` synchronously,
    // never after cancel_http(id). Returns a non-zero id.
    virtual u64 http_request(const HttpRequest& req, HttpCallback cb) = 0;
    virtual void cancel_http(u64 id) = 0;

    virtual TimePoint now() const { return Clock::now(); }
};

enum class PortMapProtocol : u8 { pcp, natpmp, upnp };
const char* port_map_protocol_name(PortMapProtocol p);  // "PCP", "NAT-PMP", "UPnP"

enum class PortMapState : u8 {
    disabled,     // turned off, not running, or not needed (PCP worked, so NAT-PMP was not tried)
    discovering,  // looking for the router / waiting for its answer
    mapped,       // at least one port is forwarded
    failed,       // the router answered but refused, or stopped answering
    unsupported,  // no router answered this protocol
};
const char* port_map_state_name(PortMapState s);

struct PortMappingStatus {
    MapTransport transport = MapTransport::tcp;
    u16 internal_port = 0;
    u16 external_port = 0;  // 0 until mapped
    PortMapState state = PortMapState::disabled;
    std::string error;
    std::optional<TimePoint> expires;  // nullopt: permanent or unknown
};

struct PortMapProtocolStatus {
    PortMapProtocol protocol = PortMapProtocol::upnp;
    PortMapState state = PortMapState::disabled;
    std::optional<IpAddress> external_ip;
    u16 external_port = 0;  // of the first mapped port (TCP preferred)
    std::string error;      // plain language, empty when fine
    std::string router_name;          // UPnP friendlyName
    std::string router_model;         // UPnP modelName (+ number)
    std::string router_manufacturer;
    std::string service;              // UPnP service type in use
    std::vector<PortMappingStatus> mappings;
};

struct PortMapStatus {
    PortMapProtocolStatus pcp, natpmp, upnp;
    bool any_mapped = false;
    std::optional<IpAddress> external_ip;
    bool external_ip_private = false;  // the router itself is behind another NAT (double NAT / CGNAT)
    std::optional<IpAddress> gateway;
    std::string summary;               // one line for the UI
};

struct PortMapConfig {
    bool enable_natpmp = true;  // PCP, falling back to NAT-PMP
    bool enable_upnp = true;
    u32 pmp_lifetime = 7200;    // requested PCP/NAT-PMP lifetime (seconds)
    u32 upnp_lease = 3600;      // requested UPnP lease; 0 = permanent
    std::string description = "Monsoon";
    Millis pmp_initial_timeout{250};  // doubles per retransmission (RFC 6886)
    int pmp_attempts = 4;
    Millis ssdp_wait{3000};     // how long to collect M-SEARCH replies
    int ssdp_sends = 2;
    Millis http_timeout{5000};
    Seconds retry_interval{600};  // retry discovery after a failure
    Seconds upnp_refresh{1200};   // re-add permanent UPnP mappings (routers reboot)
    Millis stop_timeout{2000};
};

class PortMapper {
public:
    explicit PortMapper(PortMapIo& io, PortMapConfig cfg = {});
    ~PortMapper();
    PortMapper(const PortMapper&) = delete;
    PortMapper& operator=(const PortMapper&) = delete;

    std::function<void()> on_status_changed;
    // A router's internet address (only publicly routable ones are reported).
    std::function<void(const IpAddress& ip)> on_external_ip;
    // A port is forwarded; announce `external_port` to trackers/DHT.
    std::function<void(MapTransport transport, u16 internal_port, u16 external_port)> on_mapped;
    // All delete requests after stop() were answered or timed out.
    std::function<void()> on_stopped;

    // Ports to forward (0 = none). May be called while running.
    void set_ports(u16 tcp_port, u16 udp_port, TimePoint now);
    void start(TimePoint now);
    void stop(TimePoint now);
    // Gateway or local address changed: rediscover from scratch.
    void network_changed(TimePoint now);

    void tick(TimePoint now);
    // True if the datagram came from the gateway's NAT-PMP/PCP port.
    bool on_natpmp_packet(const Endpoint& from, ByteSpan data, TimePoint now);
    // True if the datagram was an SSDP reply.
    bool on_ssdp_packet(const Endpoint& from, ByteSpan data, TimePoint now);

    PortMapStatus status() const;
    bool running() const;
    bool stopping() const;
    std::optional<TimePoint> next_wakeup() const;

    struct Impl;

private:
    std::unique_ptr<Impl> impl_;
};

}  // namespace mn::tracker
