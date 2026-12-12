// UPnP Internet Gateway Device codec: SSDP discovery messages, device
// description parsing (WANIPConnection:1/:2, WANPPPConnection:1), SOAP
// request building and response / fault parsing. Pure functions; the
// PortMapper state machine drives them.
#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "base/endpoint.hpp"
#include "base/types.hpp"

namespace mn::tracker::upnp {

inline constexpr std::string_view kIgd1 = "urn:schemas-upnp-org:device:InternetGatewayDevice:1";
inline constexpr std::string_view kIgd2 = "urn:schemas-upnp-org:device:InternetGatewayDevice:2";
inline constexpr std::string_view kWanIp1 = "urn:schemas-upnp-org:service:WANIPConnection:1";
inline constexpr std::string_view kWanIp2 = "urn:schemas-upnp-org:service:WANIPConnection:2";
inline constexpr std::string_view kWanPpp1 = "urn:schemas-upnp-org:service:WANPPPConnection:1";

Endpoint ssdp_multicast();  // 239.255.255.250:1900

// M-SEARCH request for `search_target` (e.g. kIgd1). `mx` is the maximum
// response delay in seconds.
std::string build_msearch(std::string_view search_target, int mx = 2);

struct SsdpResponse {
    std::string location;  // URL of the device description
    std::string st;        // search target / notification type
    std::string usn;
    std::string server;
};
// Parses an "HTTP/1.1 200 OK" M-SEARCH reply (or a NOTIFY ssdp:alive) that
// has a LOCATION header. nullopt otherwise.
std::optional<SsdpResponse> parse_ssdp_response(std::string_view data);

struct Service {
    std::string service_type;  // one of kWanIp2, kWanIp1, kWanPpp1
    std::string control_url;   // absolute
};

struct DeviceDescription {
    std::string friendly_name;
    std::string manufacturer;
    std::string model_name;
    std::string model_number;
    std::string device_type;   // root device type
    // WAN connection services, most preferred first (WANIPConnection:2,
    // WANIPConnection:1, WANPPPConnection:1).
    std::vector<Service> services;
};

// Parses a device description fetched from `location`. Control URLs are
// resolved against <URLBase> or else `location`. Returns nullopt for
// unparseable XML; a valid description without WAN services has an empty
// `services` list.
std::optional<DeviceDescription> parse_description(std::string_view xml, std::string_view location);

using Args = std::vector<std::pair<std::string, std::string>>;

// SOAP envelope for `action` of `service_type`.
std::string build_soap_request(std::string_view service_type, std::string_view action, const Args& args);
// Value for the SOAPACTION header, quotes included: "\"<service>#<action>\"".
std::string soap_action_header(std::string_view service_type, std::string_view action);

struct SoapResult {
    bool fault = false;
    int error_code = 0;             // UPnP error code from a fault (718, 725...), 0 if unknown
    std::string error_description;  // as sent by the router
    Args values;                    // out-arguments of a successful response
    const std::string* get(std::string_view name) const;
};
// Parses a SOAP response or fault body. nullopt when it is not SOAP at all.
std::optional<SoapResult> parse_soap_response(std::string_view body);

// Plain-language meaning of a UPnP error code ("ConflictInMappingEntry: the
// port is already forwarded to another device").
std::string error_text(int code, std::string_view description = {});

}  // namespace mn::tracker::upnp
