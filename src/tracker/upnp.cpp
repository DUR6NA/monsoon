#include "tracker/upnp.hpp"

#include <algorithm>

#include "base/strings.hpp"
#include "base/url.hpp"
#include "tracker/types.hpp"
#include "tracker/xml.hpp"

namespace mn::tracker::upnp {

namespace {

int service_rank(std::string_view type) {
    if (iequals(type, kWanIp2)) return 0;
    if (iequals(type, kWanIp1)) return 1;
    if (iequals(type, kWanPpp1)) return 2;
    return -1;
}

// A router's control URL must point at the router itself (or at least at a
// non-public address): a hostile description must not make us POST elsewhere.
bool acceptable_control_url(const Url& control, const Url& location) {
    if (control.scheme != "http" && control.scheme != "https") return false;
    if (control.host == location.host) return true;
    auto ip = IpAddress::parse(control.host);
    return ip && !ip->is_global();
}

}  // namespace

Endpoint ssdp_multicast() { return Endpoint(IpAddress::v4(239, 255, 255, 250), 1900); }

std::string build_msearch(std::string_view search_target, int mx) {
    std::string m = "M-SEARCH * HTTP/1.1\r\nHOST: 239.255.255.250:1900\r\nST: ";
    m += search_target;
    m += "\r\nMAN: \"ssdp:discover\"\r\nMX: ";
    m += std::to_string(mx < 1 ? 1 : mx);
    m += "\r\n\r\n";
    return m;
}

std::optional<SsdpResponse> parse_ssdp_response(std::string_view data) {
    if (data.empty() || data.size() > 8192) return std::nullopt;
    size_t eol = data.find('\n');
    std::string_view first = trim(data.substr(0, eol));
    bool ok_reply = istarts_with(first, "HTTP/1.") && first.size() >= 12 && first.substr(9, 3) == "200";
    bool notify = istarts_with(first, "NOTIFY ");
    if (!ok_reply && !notify) return std::nullopt;
    SsdpResponse r;
    std::string_view rest = eol == std::string_view::npos ? std::string_view{} : data.substr(eol + 1);
    for (std::string_view line : split(rest, '\n', false)) {
        line = trim(line);
        if (line.empty()) break;
        size_t colon = line.find(':');
        if (colon == std::string_view::npos) continue;
        std::string_view name = trim(line.substr(0, colon));
        std::string_view value = trim(line.substr(colon + 1));
        if (value.size() > 1024) continue;
        if (iequals(name, "LOCATION")) r.location = std::string(value);
        else if (iequals(name, "ST") || iequals(name, "NT")) r.st = std::string(value);
        else if (iequals(name, "USN")) r.usn = std::string(value);
        else if (iequals(name, "SERVER")) r.server = sanitize_remote_text(value, 200);
    }
    if (r.location.empty() || !istarts_with(r.location, "http://")) return std::nullopt;
    return r;
}

std::optional<DeviceDescription> parse_description(std::string_view xml_text, std::string_view location) {
    auto loc = Url::parse(location);
    if (!loc) return std::nullopt;
    auto root = xml::parse(xml_text);
    if (!root) return std::nullopt;
    const xml::Node* top = root->find("root");
    const xml::Node* scope = top ? top : &*root;

    DeviceDescription d;
    if (const xml::Node* dev = scope->find("device")) {
        d.friendly_name = sanitize_remote_text(dev->child_text("friendlyName"), 120);
        d.manufacturer = sanitize_remote_text(dev->child_text("manufacturer"), 120);
        d.model_name = sanitize_remote_text(dev->child_text("modelName"), 120);
        d.model_number = sanitize_remote_text(dev->child_text("modelNumber"), 60);
        d.device_type = sanitize_remote_text(dev->child_text("deviceType"), 200);
    } else if (!top) {
        return std::nullopt;  // neither <root> nor <device>: not a UPnP description
    }

    Url base = *loc;
    std::string url_base(trim(scope->child_text("URLBase")));
    if (!url_base.empty()) {
        if (auto b = Url::parse(url_base)) base = *b;
    }

    std::vector<const xml::Node*> services;
    scope->find_all("service", services);
    std::vector<std::pair<int, Service>> found;
    for (const xml::Node* s : services) {
        std::string type(trim(s->child_text("serviceType")));
        int rank = service_rank(type);
        if (rank < 0) continue;
        std::string control(trim(s->child_text("controlURL")));
        if (control.empty() || control.size() > 1024) continue;
        auto resolved = base.resolve(control);
        if (!resolved || !acceptable_control_url(*resolved, *loc)) continue;
        Service svc;
        svc.service_type = type;
        svc.control_url = resolved->to_string();
        bool dup = std::any_of(found.begin(), found.end(), [&](const auto& f) {
            return f.second.control_url == svc.control_url && iequals(f.second.service_type, svc.service_type);
        });
        if (!dup) found.emplace_back(rank, std::move(svc));
    }
    std::stable_sort(found.begin(), found.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    for (auto& f : found) d.services.push_back(std::move(f.second));
    return d;
}

std::string build_soap_request(std::string_view service_type, std::string_view action, const Args& args) {
    std::string b =
        "<?xml version=\"1.0\"?>\r\n"
        "<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\" "
        "s:encodingStyle=\"http://schemas.xmlsoap.org/soap/encoding/\">\r\n"
        "<s:Body>\r\n<u:";
    b += action;
    b += " xmlns:u=\"";
    b += xml::escape(service_type);
    b += "\">\r\n";
    for (const auto& [name, value] : args) {
        b += "<" + name + ">" + xml::escape(value) + "</" + name + ">\r\n";
    }
    b += "</u:";
    b += action;
    b += ">\r\n</s:Body>\r\n</s:Envelope>\r\n";
    return b;
}

std::string soap_action_header(std::string_view service_type, std::string_view action) {
    std::string h = "\"";
    h += service_type;
    h += "#";
    h += action;
    h += "\"";
    return h;
}

const std::string* SoapResult::get(std::string_view name) const {
    for (const auto& [k, v] : values)
        if (iequals(k, name)) return &v;
    return nullptr;
}

std::optional<SoapResult> parse_soap_response(std::string_view body) {
    auto root = xml::parse(body);
    if (!root) return std::nullopt;
    const xml::Node* env = root->find("Envelope");
    if (!env) return std::nullopt;
    const xml::Node* b = env->find("Body");
    if (!b) return std::nullopt;
    SoapResult r;
    if (const xml::Node* fault = b->find("Fault")) {
        r.fault = true;
        if (const xml::Node* ue = fault->find("UPnPError")) {
            if (auto code = parse_int(ue->child_text("errorCode")); code && *code > 0 && *code < 100000)
                r.error_code = static_cast<int>(*code);
            r.error_description = sanitize_remote_text(ue->child_text("errorDescription"), 200);
        }
        if (r.error_description.empty()) r.error_description = sanitize_remote_text(fault->child_text("faultstring"), 200);
        return r;
    }
    if (!b->children.empty()) {
        for (const auto& c : b->children.front().children) {
            if (r.values.size() >= 64) break;
            r.values.emplace_back(c.name, c.text);
        }
    }
    return r;
}

std::string error_text(int code, std::string_view description) {
    const char* meaning = nullptr;
    switch (code) {
        case 401: meaning = "invalid action (the router does not implement it)"; break;
        case 402: meaning = "invalid arguments"; break;
        case 501: meaning = "action failed"; break;
        case 606: meaning = "not authorized: UPnP port mapping is disabled or read-only on the router"; break;
        case 714: meaning = "no such mapping"; break;
        case 715: meaning = "wildcard not permitted in source IP"; break;
        case 716: meaning = "wildcard not permitted in external port"; break;
        case 718: meaning = "conflict: the port is already forwarded to another device"; break;
        case 724: meaning = "the router requires the same internal and external port"; break;
        case 725: meaning = "the router only supports permanent mappings"; break;
        case 726: meaning = "remote host must be a wildcard"; break;
        case 727: meaning = "external port must be a wildcard"; break;
        case 728: meaning = "no port mappings available (the router's table is full)"; break;
        case 729: meaning = "conflict with another port mapping mechanism"; break;
        case 732: meaning = "wildcard not permitted in internal port"; break;
        default: break;
    }
    std::string s = code > 0 ? std::to_string(code) : std::string("error");
    if (meaning) {
        s += " ";
        s += meaning;
    } else if (!description.empty()) {
        s += " ";
        s += sanitize_remote_text(description, 120);
    }
    return s;
}

}  // namespace mn::tracker::upnp
