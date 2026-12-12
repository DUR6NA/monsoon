#include <algorithm>
#include <tuple>

#include "base/byte_io.hpp"
#include "base/strings.hpp"
#include "base/test.hpp"
#include "tracker/natpmp.hpp"
#include "tracker/portmap.hpp"
#include "tracker/upnp.hpp"
#include "tracker/xml.hpp"

using namespace mn;
using namespace mn::tracker;

namespace {

bool contains(std::string_view hay, std::string_view needle) { return hay.find(needle) != std::string_view::npos; }

// A typical miniupnpd / TP-Link style IGD v1 description.
const char* kIgd1Description = R"(<?xml version="1.0"?>
<root xmlns="urn:schemas-upnp-org:device-1-0">
  <specVersion><major>1</major><minor>0</minor></specVersion>
  <device>
    <deviceType>urn:schemas-upnp-org:device:InternetGatewayDevice:1</deviceType>
    <friendlyName>TP-LINK Archer C7</friendlyName>
    <manufacturer>TP-LINK</manufacturer>
    <manufacturerURL>http://www.tp-link.com</manufacturerURL>
    <modelDescription>AC1750 Wireless Dual Band Gigabit Router</modelDescription>
    <modelName>Archer C7</modelName>
    <modelNumber>5.0</modelNumber>
    <UDN>uuid:upnp-InternetGatewayDevice-1_0-12345678900001</UDN>
    <serviceList>
      <service>
        <serviceType>urn:schemas-upnp-org:service:Layer3Forwarding:1</serviceType>
        <serviceId>urn:upnp-org:serviceId:L3Forwarding1</serviceId>
        <SCPDURL>/l3f.xml</SCPDURL>
        <controlURL>/l3f</controlURL>
        <eventSubURL>/l3f</eventSubURL>
      </service>
    </serviceList>
    <deviceList>
      <device>
        <deviceType>urn:schemas-upnp-org:device:WANDevice:1</deviceType>
        <friendlyName>WANDevice</friendlyName>
        <serviceList>
          <service>
            <serviceType>urn:schemas-upnp-org:service:WANCommonInterfaceConfig:1</serviceType>
            <serviceId>urn:upnp-org:serviceId:WANCommonIFC1</serviceId>
            <SCPDURL>/WANCfg.xml</SCPDURL>
            <controlURL>/ctl/CmnIfCfg</controlURL>
            <eventSubURL>/evt/CmnIfCfg</eventSubURL>
          </service>
        </serviceList>
        <deviceList>
          <device>
            <deviceType>urn:schemas-upnp-org:device:WANConnectionDevice:1</deviceType>
            <friendlyName>WANConnectionDevice</friendlyName>
            <serviceList>
              <service>
                <serviceType>urn:schemas-upnp-org:service:WANIPConnection:1</serviceType>
                <serviceId>urn:upnp-org:serviceId:WANIPConn1</serviceId>
                <SCPDURL>/WANIPCn.xml</SCPDURL>
                <controlURL>/ctl/IPConn</controlURL>
                <eventSubURL>/evt/IPConn</eventSubURL>
              </service>
            </serviceList>
          </device>
        </deviceList>
      </device>
    </deviceList>
    <presentationURL>http://192.168.0.1/</presentationURL>
  </device>
</root>
)";

// A FRITZ!Box style IGD v2 description: URLBase, relative control URLs,
// WANPPPConnection next to WANIPConnection:2, plus a hostile entry.
const char* kIgd2Description = R"(<?xml version="1.0"?>
<!-- generated -->
<root xmlns="urn:schemas-upnp-org:device-1-0" xmlns:dlna="urn:schemas-dlna-org:device-1-0">
<specVersion><major>1</major><minor>0</minor></specVersion>
<URLBase>http://192.168.178.1:49000/</URLBase>
<device>
<deviceType>urn:schemas-upnp-org:device:InternetGatewayDevice:2</deviceType>
<friendlyName>FRITZ!Box 7590 &amp; Co</friendlyName>
<manufacturer>AVM Berlin</manufacturer>
<modelName>FRITZ!Box 7590</modelName>
<modelNumber>avm</modelNumber>
<UDN>uuid:75802409-bccb-40e7-8e6c-3431C4AAAAAA</UDN>
<iconList><icon><mimetype>image/gif</mimetype><width>118</width><height>119</height><depth>8</depth><url>/ligd.gif</url></icon></iconList>
<serviceList><service><serviceType>urn:schemas-any-com:service:Any:1</serviceType><serviceId>urn:any-com:serviceId:any1</serviceId><controlURL>/igdupnp/control/any</controlURL><eventSubURL>/igdupnp/control/any</eventSubURL><SCPDURL>/any.xml</SCPDURL></service></serviceList>
<deviceList><device>
<deviceType>urn:schemas-upnp-org:device:WANDevice:2</deviceType>
<friendlyName>WANDevice - FRITZ!Box 7590</friendlyName>
<deviceList><device>
<deviceType>urn:schemas-upnp-org:device:WANConnectionDevice:2</deviceType>
<friendlyName>WANConnectionDevice - FRITZ!Box 7590</friendlyName>
<serviceList>
<service><serviceType>urn:schemas-upnp-org:service:WANDSLLinkConfig:1</serviceType><controlURL>/igd2upnp/control/WANDSLLinkC1</controlURL></service>
<service><serviceType>urn:schemas-upnp-org:service:WANPPPConnection:1</serviceType><serviceId>urn:upnp-org:serviceId:WANPPPConn1</serviceId><controlURL>/igd2upnp/control/WANPPPConn1</controlURL><eventSubURL>/igd2upnp/control/WANPPPConn1</eventSubURL><SCPDURL>/igd2conntSCPD.xml</SCPDURL></service>
<service><serviceType>urn:schemas-upnp-org:service:WANIPConnection:2</serviceType><serviceId>urn:upnp-org:serviceId:WANIPConn1</serviceId><controlURL>igd2upnp/control/WANIPConn1</controlURL><eventSubURL>/igd2upnp/control/WANIPConn1</eventSubURL><SCPDURL>/igd2ipconnSCPD.xml</SCPDURL></service>
<service><serviceType>urn:schemas-upnp-org:service:WANIPConnection:1</serviceType><controlURL>http://8.8.8.8/steal</controlURL></service>
<service><serviceType>urn:schemas-upnp-org:service:WANIPv6FirewallControl:1</serviceType><controlURL>/igd2upnp/control/WANIPv6Firewall1</controlURL></service>
</serviceList>
</device></deviceList>
</device></deviceList>
<presentationURL>http://fritz.box</presentationURL>
</device>
</root>)";

std::string soap_ok(std::string_view action, std::string_view inner) {
    return std::string(R"(<?xml version="1.0"?>
<s:Envelope xmlns:s="http://schemas.xmlsoap.org/soap/envelope/" s:encodingStyle="http://schemas.xmlsoap.org/soap/encoding/"><s:Body><u:)") +
           std::string(action) + R"(Response xmlns:u="urn:schemas-upnp-org:service:WANIPConnection:1">)" +
           std::string(inner) + "</u:" + std::string(action) + "Response></s:Body></s:Envelope>\r\n";
}

std::string soap_fault(int code, std::string_view desc) {
    return R"(<?xml version="1.0"?>
<s:Envelope xmlns:s="http://schemas.xmlsoap.org/soap/envelope/" s:encodingStyle="http://schemas.xmlsoap.org/soap/encoding/"><s:Body><s:Fault><faultcode>s:Client</faultcode><faultstring>UPnPError</faultstring><detail><UPnPError xmlns="urn:schemas-upnp-org:control-1-0"><errorCode>)" +
           std::to_string(code) + "</errorCode><errorDescription>" + std::string(desc) +
           "</errorDescription></UPnPError></detail></s:Fault></s:Body></s:Envelope>";
}

std::string ssdp_reply(std::string_view location) {
    return "HTTP/1.1 200 OK\r\nCACHE-CONTROL: max-age=120\r\n"
           "ST: urn:schemas-upnp-org:device:InternetGatewayDevice:1\r\n"
           "USN: uuid:abc::urn:schemas-upnp-org:device:InternetGatewayDevice:1\r\nEXT:\r\n"
           "SERVER: Linux/3.14 UPnP/1.0 miniupnpd/2.1\r\nLOCATION: " +
           std::string(location) + "\r\n\r\n";
}

struct FakePmIo : PortMapIo {
    struct Req {
        u64 id;
        HttpRequest req;
        HttpCallback cb;
        bool cancelled = false;
        bool done = false;
    };
    TimePoint t = TimePoint{} + std::chrono::hours(5);
    Network net;
    std::vector<std::pair<Endpoint, Bytes>> natpmp;
    std::vector<std::pair<Endpoint, std::string>> ssdp;
    std::vector<Req> http;
    u64 next = 1;

    Network network() override { return net; }
    void send_natpmp(const Endpoint& to, ByteSpan d) override { natpmp.emplace_back(to, Bytes(d.begin(), d.end())); }
    void send_ssdp(const Endpoint& to, ByteSpan d) override { ssdp.emplace_back(to, to_string(d)); }
    u64 http_request(const HttpRequest& r, HttpCallback cb) override {
        http.push_back({next, r, std::move(cb)});
        return next++;
    }
    void cancel_http(u64 id) override {
        for (auto& h : http)
            if (h.id == id) h.cancelled = true;
    }
    TimePoint now() const override { return t; }

    void reply(size_t i, int status, std::string body) {
        REQUIRE(i < http.size() && !http[i].done && !http[i].cancelled);
        http[i].done = true;
        HttpCallback cb = http[i].cb;
        cb({}, status, std::move(body));
    }
    std::string header(size_t i, std::string_view name) const {
        for (const auto& [k, v] : http[i].req.headers)
            if (iequals(k, name)) return v;
        return {};
    }
    std::string soap_arg(size_t i, std::string_view name) const {
        const std::string& b = http[i].req.body;
        std::string open = "<" + std::string(name) + ">";
        auto s = b.find(open);
        if (s == std::string::npos) return "<missing>";
        s += open.size();
        auto e = b.find('<', s);
        return b.substr(s, e - s);
    }
};

Bytes pcp_reply(const Bytes& req, u8 result, u32 lifetime, u32 epoch, IpAddress ext, u16 ext_port = 0) {
    Bytes b;
    ByteWriter w(b);
    w.u8_(2);
    w.u8_(0x81);
    w.u8_(0);
    w.u8_(result);
    w.u32_(lifetime);
    w.u32_(epoch);
    w.zeros(12);
    w.bytes(ByteSpan(req).subspan(24, 12));
    w.u8_(req[36]);
    w.zeros(3);
    w.u16_(load_be16(&req[40]));
    w.u16_(ext_port ? ext_port : load_be16(&req[42]));
    w.zeros(10);
    w.u8_(0xff);
    w.u8_(0xff);
    w.bytes(ext.span());
    return b;
}

Bytes natpmp_map_reply(const Bytes& req, u16 result, u32 epoch, u16 ext_port = 0) {
    Bytes b;
    ByteWriter w(b);
    w.u8_(0);
    w.u8_(static_cast<u8>(128 + req[1]));
    w.u16_(result);
    w.u32_(epoch);
    w.u16_(load_be16(&req[4]));
    w.u16_(ext_port ? ext_port : load_be16(&req[6]));
    w.u32_(load_be32(&req[8]));
    return b;
}

const Endpoint kGw(IpAddress::v4(192, 168, 1, 1), 5351);

struct Events {
    std::vector<std::tuple<MapTransport, u16, u16>> mapped;
    std::vector<IpAddress> ips;
    int status = 0;
    bool stopped = false;
    void attach(PortMapper& pm) {
        pm.on_mapped = [this](MapTransport t, u16 i, u16 e) { mapped.emplace_back(t, i, e); };
        pm.on_external_ip = [this](const IpAddress& ip) { ips.push_back(ip); };
        pm.on_status_changed = [this] { ++status; };
        pm.on_stopped = [this] { stopped = true; };
    }
};

}  // namespace

// --------------------------------------------------------------------- codecs

TEST(natpmp_packet_vectors) {
    CHECK(natpmp::build_external_address_request() == Bytes({0, 0}));
    CHECK(natpmp::build_map_request(MapTransport::tcp, 51413, 51413, 7200) ==
          Bytes({0, 2, 0, 0, 0xC8, 0xD5, 0xC8, 0xD5, 0x00, 0x00, 0x1C, 0x20}));
    CHECK(natpmp::build_map_request(MapTransport::udp, 6881, 0, 0) == Bytes({0, 1, 0, 0, 0x1A, 0xE1, 0, 0, 0, 0, 0, 0}));

    auto a = natpmp::parse_natpmp_response(Bytes{0, 128, 0, 0, 0, 0, 0, 100, 203, 0, 113, 5});
    REQUIRE(a);
    CHECK(a->is_address());
    CHECK_EQ(a->epoch, u32(100));
    CHECK_EQ(a->external_ip.to_string(), std::string("203.0.113.5"));

    auto m = natpmp::parse_natpmp_response(Bytes{0, 130, 0, 0, 0, 0, 0, 5, 0xC8, 0xD5, 0xC8, 0xD6, 0, 0, 0x1C, 0x20});
    REQUIRE(m);
    CHECK(m->is_map());
    CHECK(m->transport() == MapTransport::tcp);
    CHECK_EQ(m->internal_port, u16(51413));
    CHECK_EQ(m->external_port, u16(51414));
    CHECK_EQ(m->lifetime, u32(7200));

    auto err = natpmp::parse_natpmp_response(Bytes{0, 129, 0, 3, 0, 0, 0, 5});
    REQUIRE(err);
    CHECK_EQ(err->result, u16(3));
    CHECK(contains(natpmp::natpmp_result_text(err->result), "network failure"));

    CHECK(!natpmp::parse_natpmp_response(Bytes{0, 1, 0, 0, 0, 0, 0, 0}));        // a request
    CHECK(!natpmp::parse_natpmp_response(Bytes{1, 128, 0, 0, 0, 0, 0, 0, 1, 2, 3, 4}));  // version
    CHECK(!natpmp::parse_natpmp_response(Bytes{0, 128, 0, 0}));                  // short
    CHECK(!natpmp::parse_natpmp_response(Bytes{0, 130, 0, 0, 0, 0, 0, 5, 1}));  // truncated success
    CHECK(natpmp::is_natpmp_version_rejection(Bytes{0, 0x81, 0, 1, 0, 0, 0, 9}));
    CHECK(!natpmp::is_natpmp_version_rejection(Bytes{0, 0x81, 0, 0, 0, 0, 0, 9}));
}

TEST(pcp_packet_vectors) {
    natpmp::Nonce nonce{1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12};
    Bytes req = natpmp::build_pcp_map_request(MapTransport::udp, 6881, 6881, 7200, IpAddress::v4(192, 168, 1, 10), nonce);
    Bytes expected = {2,    1,    0,    0,    0,    0,    0x1C, 0x20,                          // header
                      0,    0,    0,    0,    0,    0,    0,    0,    0, 0, 0xff, 0xff,       // client ip
                      192,  168,  1,    10,                                                   //
                      1,    2,    3,    4,    5,    6,    7,    8,    9, 10, 11, 12,          // nonce
                      17,   0,    0,    0,    0x1A, 0xE1, 0x1A, 0xE1,                        // proto, ports
                      0,    0,    0,    0,    0,    0,    0,    0,    0, 0, 0xff, 0xff, 0, 0, 0, 0};
    CHECK(req == expected);

    Bytes resp = pcp_reply(req, 0, 3600, 1234, IpAddress::v4(203, 0, 113, 7), 40000);
    auto r = natpmp::parse_pcp_response(resp);
    REQUIRE(r);
    CHECK_EQ(r->result, u8(0));
    CHECK_EQ(r->opcode, natpmp::kPcpOpMap);
    CHECK_EQ(r->lifetime, u32(3600));
    CHECK_EQ(r->epoch, u32(1234));
    REQUIRE(r->has_map);
    CHECK(r->nonce == nonce);
    CHECK_EQ(r->protocol, u8(17));
    CHECK_EQ(r->internal_port, u16(6881));
    CHECK_EQ(r->external_port, u16(40000));
    CHECK_EQ(r->external_ip.to_string(), std::string("203.0.113.7"));

    Bytes odd = resp;
    odd.push_back(0);
    CHECK(!natpmp::parse_pcp_response(odd));  // not a multiple of 4
    Bytes request_bit = resp;
    request_bit[1] = 0x01;
    CHECK(!natpmp::parse_pcp_response(request_bit));
    CHECK(!natpmp::parse_pcp_response(ByteSpan(resp).subspan(0, 20)));
    CHECK(contains(natpmp::pcp_result_text(natpmp::pcp_address_mismatch), "another NAT"));
}

TEST(xml_tolerant_parsing) {
    auto doc = xml::parse(
        "<s:Envelope><s:Body><u:X><A>1 &amp; 2 &#65;&#x42;&lt;&unknown;</A><B><![CDATA[<raw>]]></B><C/>"
        "<D attr=\"x>y\" other='q'>t</D></u:X></s:Body></s:Envelope>");
    REQUIRE(doc);
    const xml::Node* x = doc->find("X");
    REQUIRE(x);
    CHECK_EQ(x->child_text("A"), std::string("1 & 2 AB<&unknown;"));
    CHECK_EQ(x->child_text("b"), std::string("<raw>"));  // case-insensitive lookup
    CHECK(x->child("C") != nullptr);
    CHECK_EQ(x->child_text("D"), std::string("t"));

    // Mismatched and stray end tags.
    auto m = xml::parse("<a><b><c>text</b><d>x</d></zz>tail</a>");
    REQUIRE(m);
    const xml::Node* a = m->child("a");
    REQUIRE(a);
    REQUIRE(a->children.size() == 2);
    CHECK_EQ(a->children[0].name, std::string("b"));
    CHECK_EQ(a->children[0].child_text("c"), std::string("text"));
    CHECK_EQ(a->children[1].text, std::string("x"));
    CHECK_EQ(a->text, std::string("tail"));

    auto pro = xml::parse("<?xml version='1.0'?><!DOCTYPE root [<!ENTITY x 'y>'>]><!-- c > --><root> t </root>");
    REQUIRE(pro);
    CHECK_EQ(pro->child_text("root"), std::string("t"));

    std::string deep;
    for (int i = 0; i < 100; ++i) deep += "<x>";
    CHECK(!xml::parse(deep));
    CHECK(!xml::parse("no xml here"));
    CHECK(!xml::parse(std::string(600 * 1024, ' ')));
    CHECK(xml::parse("<a><b").has_value());  // unterminated: tolerated, no crash
    CHECK_EQ(xml::escape("<a&'\">"), std::string("&lt;a&amp;&apos;&quot;&gt;"));
}

TEST(upnp_parse_igd1_description) {
    auto d = upnp::parse_description(kIgd1Description, "http://192.168.0.1:1900/gatedesc.xml");
    REQUIRE(d);
    CHECK_EQ(d->friendly_name, std::string("TP-LINK Archer C7"));
    CHECK_EQ(d->manufacturer, std::string("TP-LINK"));
    CHECK_EQ(d->model_name, std::string("Archer C7"));
    CHECK_EQ(d->model_number, std::string("5.0"));
    CHECK_EQ(d->device_type, std::string(upnp::kIgd1));
    REQUIRE(d->services.size() == 1);
    CHECK_EQ(d->services[0].service_type, std::string(upnp::kWanIp1));
    CHECK_EQ(d->services[0].control_url, std::string("http://192.168.0.1:1900/ctl/IPConn"));
}

TEST(upnp_parse_igd2_description) {
    auto d = upnp::parse_description(kIgd2Description, "http://192.168.178.1:49000/igd2desc.xml");
    REQUIRE(d);
    CHECK_EQ(d->friendly_name, std::string("FRITZ!Box 7590 & Co"));
    CHECK_EQ(d->manufacturer, std::string("AVM Berlin"));
    REQUIRE(d->services.size() == 2);  // the off-LAN control URL is dropped
    CHECK_EQ(d->services[0].service_type, std::string(upnp::kWanIp2));
    CHECK_EQ(d->services[0].control_url, std::string("http://192.168.178.1:49000/igd2upnp/control/WANIPConn1"));
    CHECK_EQ(d->services[1].service_type, std::string(upnp::kWanPpp1));
    CHECK_EQ(d->services[1].control_url, std::string("http://192.168.178.1:49000/igd2upnp/control/WANPPPConn1"));

    // A media renderer is a UPnP device but not a gateway.
    auto tv = upnp::parse_description(
        "<root><device><deviceType>urn:schemas-upnp-org:device:MediaRenderer:1</deviceType>"
        "<friendlyName>Living room TV</friendlyName></device></root>",
        "http://192.168.0.50:8080/desc.xml");
    REQUIRE(tv);
    CHECK(tv->services.empty());
    CHECK(!upnp::parse_description("<html><body>nope</body></html>", "http://192.168.0.1/"));
    CHECK(!upnp::parse_description("garbage", "http://192.168.0.1/"));
}

TEST(upnp_ssdp_and_soap_codecs) {
    std::string ms = upnp::build_msearch(upnp::kIgd1, 2);
    CHECK_EQ(ms, std::string("M-SEARCH * HTTP/1.1\r\nHOST: 239.255.255.250:1900\r\n"
                             "ST: urn:schemas-upnp-org:device:InternetGatewayDevice:1\r\n"
                             "MAN: \"ssdp:discover\"\r\nMX: 2\r\n\r\n"));
    auto r = upnp::parse_ssdp_response(ssdp_reply("http://192.168.0.1:1900/gatedesc.xml"));
    REQUIRE(r);
    CHECK_EQ(r->location, std::string("http://192.168.0.1:1900/gatedesc.xml"));
    CHECK_EQ(r->st, std::string(upnp::kIgd1));
    CHECK(contains(r->server, "miniupnpd"));
    auto notify = upnp::parse_ssdp_response(
        "NOTIFY * HTTP/1.1\r\nHOST: 239.255.255.250:1900\r\nNT: upnp:rootdevice\r\nNTS: ssdp:alive\r\n"
        "Location: http://192.168.0.1:5000/rootDesc.xml\r\n\r\n");
    REQUIRE(notify);
    CHECK_EQ(notify->st, std::string("upnp:rootdevice"));
    CHECK(!upnp::parse_ssdp_response("HTTP/1.1 404 Not Found\r\nLOCATION: http://x/\r\n\r\n"));
    CHECK(!upnp::parse_ssdp_response("HTTP/1.1 200 OK\r\nST: x\r\n\r\n"));
    CHECK(!upnp::parse_ssdp_response("M-SEARCH * HTTP/1.1\r\nHOST: 239.255.255.250:1900\r\n\r\n"));
    CHECK(!upnp::parse_ssdp_response("HTTP/1.1 200 OK\r\nLOCATION: file:///etc/passwd\r\n\r\n"));

    std::string body = upnp::build_soap_request(upnp::kWanIp1, "AddPortMapping",
                                                {{"NewRemoteHost", ""}, {"NewPortMappingDescription", "Monsoon <TCP>"}});
    CHECK(contains(body, "<u:AddPortMapping xmlns:u=\"urn:schemas-upnp-org:service:WANIPConnection:1\">"));
    CHECK(contains(body, "<NewRemoteHost></NewRemoteHost>"));
    CHECK(contains(body, "<NewPortMappingDescription>Monsoon &lt;TCP&gt;</NewPortMappingDescription>"));
    CHECK(contains(body, "</u:AddPortMapping>"));
    CHECK_EQ(upnp::soap_action_header(upnp::kWanIp1, "AddPortMapping"),
             std::string("\"urn:schemas-upnp-org:service:WANIPConnection:1#AddPortMapping\""));

    auto ok = upnp::parse_soap_response(
        soap_ok("GetExternalIPAddress", "<NewExternalIPAddress>203.0.113.77</NewExternalIPAddress>"));
    REQUIRE(ok);
    CHECK(!ok->fault);
    REQUIRE(ok->get("NewExternalIPAddress"));
    CHECK_EQ(*ok->get("NewExternalIPAddress"), std::string("203.0.113.77"));
    auto f = upnp::parse_soap_response(soap_fault(718, "ConflictInMappingEntry"));
    REQUIRE(f);
    CHECK(f->fault);
    CHECK_EQ(f->error_code, 718);
    CHECK_EQ(f->error_description, std::string("ConflictInMappingEntry"));
    CHECK(contains(upnp::error_text(718), "conflict"));
    CHECK_EQ(upnp::error_text(799, "WeirdError"), std::string("799 WeirdError"));
    CHECK(!upnp::parse_soap_response("<html/>"));
    CHECK(!upnp::parse_soap_response(""));
}

// ---------------------------------------------------------------- PortMapper

TEST(portmap_pcp_maps_renews_and_deletes) {
    FakePmIo io;
    io.net.gateway = IpAddress::v4(192, 168, 1, 1);
    io.net.local = IpAddress::v4(192, 168, 1, 10);
    PortMapConfig cfg;
    cfg.enable_upnp = false;
    PortMapper pm(io, cfg);
    Events ev;
    ev.attach(pm);
    pm.set_ports(51413, 51413, io.t);
    pm.start(io.t);
    CHECK_EQ(ev.status, 0);  // not re-entrant
    REQUIRE(io.natpmp.size() == 2);
    for (const auto& [to, d] : io.natpmp) {
        CHECK(to == kGw);
        CHECK_EQ(d.size(), size_t(60));
        CHECK_EQ(d[0], u8(2));
    }
    CHECK(pm.status().pcp.state == PortMapState::discovering);
    CHECK(contains(pm.status().summary, "Looking for a router"));

    // Replies from anyone but the gateway are not ours.
    CHECK(!pm.on_natpmp_packet(Endpoint(IpAddress::v4(192, 168, 1, 66), 5351),
                               pcp_reply(io.natpmp[0].second, 0, 7200, 10, IpAddress::v4(1, 1, 1, 1)), io.t));
    for (size_t i = 0; i < 2; ++i)
        CHECK(pm.on_natpmp_packet(kGw, pcp_reply(io.natpmp[i].second, 0, 7200, 1000, IpAddress::v4(203, 0, 113, 7)),
                                  io.t));
    REQUIRE(ev.mapped.size() == 2);
    CHECK(std::get<0>(ev.mapped[0]) == MapTransport::tcp);
    CHECK_EQ(std::get<2>(ev.mapped[0]), u16(51413));
    REQUIRE(ev.ips.size() == 1);
    CHECK_EQ(ev.ips[0].to_string(), std::string("203.0.113.7"));
    PortMapStatus st = pm.status();
    CHECK(st.pcp.state == PortMapState::mapped);
    CHECK_EQ(st.pcp.external_port, u16(51413));
    CHECK(st.natpmp.state == PortMapState::disabled);
    CHECK(st.any_mapped);
    CHECK_EQ(st.summary, std::string("Port 51413 forwarded via PCP"));
    REQUIRE(st.pcp.mappings.size() == 2);
    REQUIRE(st.pcp.mappings[0].expires);

    // Renewal at half the lifetime, with the same nonce.
    io.t += Seconds(3599);
    pm.tick(io.t);
    CHECK_EQ(io.natpmp.size(), size_t(2));
    io.t += Seconds(1);
    pm.tick(io.t);
    REQUIRE(io.natpmp.size() == 4);
    CHECK(std::equal(io.natpmp[2].second.begin() + 24, io.natpmp[2].second.begin() + 36,
                     io.natpmp[0].second.begin() + 24));
    for (size_t i = 2; i < 4; ++i)
        pm.on_natpmp_packet(kGw, pcp_reply(io.natpmp[i].second, 0, 7200, 4600, IpAddress::v4(203, 0, 113, 7)), io.t);
    CHECK_EQ(ev.mapped.size(), size_t(2));  // same ports: no new event
    CHECK_EQ(ev.ips.size(), size_t(1));

    // Router reboot detected by the epoch: re-map immediately.
    io.t += Seconds(100);
    Bytes addr_like = pcp_reply(io.natpmp[2].second, 0, 7200, 5, IpAddress::v4(203, 0, 113, 7));
    pm.on_natpmp_packet(kGw, addr_like, io.t);  // not in flight: ignored as a mapping, but epoch is noted
    pm.tick(io.t);

    // Stop deletes the mappings (lifetime 0).
    size_t before = io.natpmp.size();
    pm.stop(io.t);
    CHECK(pm.stopping());
    REQUIRE(io.natpmp.size() >= before + 2);
    const Bytes& del = io.natpmp.back().second;
    CHECK_EQ(load_be32(&del[4]), u32(0));
    CHECK(!ev.stopped);
    for (size_t i = before; i < io.natpmp.size(); ++i)
        pm.on_natpmp_packet(kGw, pcp_reply(io.natpmp[i].second, 0, 0, 5000, IpAddress::v4(203, 0, 113, 7)), io.t);
    pm.tick(io.t);
    CHECK(ev.stopped);
    CHECK(!pm.stopping());
    CHECK(!pm.running());
}

TEST(portmap_falls_back_to_natpmp) {
    FakePmIo io;
    io.net.gateway = IpAddress::v4(192, 168, 1, 1);
    io.net.local = IpAddress::v4(192, 168, 1, 10);
    PortMapConfig cfg;
    cfg.enable_upnp = false;
    PortMapper pm(io, cfg);
    Events ev;
    ev.attach(pm);
    pm.set_ports(51413, 51413, io.t);
    pm.start(io.t);
    REQUIRE(io.natpmp.size() == 2);
    // A NAT-PMP-only router rejects the PCP version.
    CHECK(pm.on_natpmp_packet(kGw, Bytes{0, 0x81, 0, 1, 0, 0, 0, 50}, io.t));
    REQUIRE(io.natpmp.size() == 5);  // external address + two mappings
    CHECK(io.natpmp[2].second == Bytes({0, 0}));
    CHECK_EQ(io.natpmp[3].second.size(), size_t(12));
    PortMapStatus st = pm.status();
    CHECK(st.pcp.state == PortMapState::unsupported);
    CHECK(contains(st.pcp.error, "NAT-PMP"));
    CHECK(st.natpmp.state == PortMapState::discovering);

    pm.on_natpmp_packet(kGw, Bytes{0, 128, 0, 0, 0, 0, 0, 51, 198, 51, 100, 23}, io.t);
    pm.on_natpmp_packet(kGw, natpmp_map_reply(io.natpmp[3].second, 0, 51, 51500), io.t);
    pm.on_natpmp_packet(kGw, natpmp_map_reply(io.natpmp[4].second, 0, 51), io.t);
    st = pm.status();
    CHECK(st.natpmp.state == PortMapState::mapped);
    REQUIRE(st.natpmp.external_ip);
    CHECK_EQ(st.natpmp.external_ip->to_string(), std::string("198.51.100.23"));
    CHECK_EQ(st.natpmp.external_port, u16(51500));
    CHECK_EQ(st.summary, std::string("Port 51413 forwarded via NAT-PMP (external port 51500)"));
    REQUIRE(ev.mapped.size() == 2);
    CHECK_EQ(std::get<2>(ev.mapped[0]), u16(51500));

    // A refusal is reported in plain language.
    FakePmIo io2;
    io2.net = io.net;
    PortMapper pm2(io2, cfg);
    pm2.set_ports(6881, 0, io2.t);
    pm2.start(io2.t);
    pm2.on_natpmp_packet(kGw, Bytes{0, 0x81, 0, 1, 0, 0, 0, 50}, io2.t);
    REQUIRE(io2.natpmp.size() == 3);
    pm2.on_natpmp_packet(kGw, natpmp_map_reply(io2.natpmp[2].second, 2, 51), io2.t);
    st = pm2.status();
    CHECK(st.natpmp.state == PortMapState::failed);
    CHECK(starts_with(st.summary, "Router refused mapping: not authorized"));
}

TEST(portmap_no_router_answers) {
    FakePmIo io;
    io.net.gateway = IpAddress::v4(192, 168, 1, 1);
    io.net.local = IpAddress::v4(192, 168, 1, 10);
    PortMapper pm(io, PortMapConfig{});
    pm.set_ports(51413, 51413, io.t);
    pm.start(io.t);
    CHECK_EQ(io.ssdp.size(), size_t(6));  // 3 search targets, multicast + gateway
    CHECK(io.ssdp[0].first == upnp::ssdp_multicast());
    CHECK(contains(io.ssdp[0].second, "ST: urn:schemas-upnp-org:device:InternetGatewayDevice:1"));
    for (int i = 0; i < 100; ++i) {
        io.t += Millis(100);
        pm.tick(io.t);
    }
    CHECK_EQ(io.ssdp.size(), size_t(12));  // one retransmission
    CHECK_EQ(io.natpmp.size(), size_t(8 + 12));  // PCP 2x4, then NAT-PMP (address + 2 maps) x4
    PortMapStatus st = pm.status();
    CHECK(st.pcp.state == PortMapState::unsupported);
    CHECK(st.natpmp.state == PortMapState::unsupported);
    CHECK(st.upnp.state == PortMapState::unsupported);
    CHECK_EQ(st.upnp.error, std::string("No UPnP router answered"));
    CHECK_EQ(st.summary, std::string("No router answered UPnP, NAT-PMP or PCP"));
    CHECK(!st.any_mapped);

    // Retried later.
    size_t sent = io.natpmp.size();
    io.t += Seconds(600);
    pm.tick(io.t);
    CHECK(io.natpmp.size() > sent);

    FakePmIo none;
    PortMapper pm2(none, PortMapConfig{});
    pm2.set_ports(1, 1, none.t);
    pm2.start(none.t);
    CHECK_EQ(pm2.status().summary, std::string("No router found (no IPv4 default gateway)"));
}

TEST(portmap_upnp_igd1_flow_with_conflict_and_permanent_lease) {
    FakePmIo io;
    io.net.gateway = IpAddress::v4(192, 168, 0, 1);
    io.net.local = IpAddress::v4(192, 168, 0, 10);
    PortMapConfig cfg;
    cfg.enable_natpmp = false;
    PortMapper pm(io, cfg);
    Events ev;
    ev.attach(pm);
    pm.set_ports(51413, 51413, io.t);
    pm.start(io.t);
    REQUIRE(io.ssdp.size() == 6);
    Endpoint router(IpAddress::v4(192, 168, 0, 1), 1900);
    Endpoint tv(IpAddress::v4(192, 168, 0, 50), 1900);

    CHECK(pm.on_ssdp_packet(router, as_bytes(ssdp_reply("http://192.168.0.1:1900/gatedesc.xml")), io.t));
    CHECK(pm.on_ssdp_packet(router, as_bytes(ssdp_reply("http://192.168.0.1:1900/gatedesc.xml")), io.t));  // dup
    CHECK(pm.on_ssdp_packet(tv, as_bytes(ssdp_reply("http://192.168.0.50:8080/desc.xml")), io.t));
    CHECK(pm.on_ssdp_packet(Endpoint(IpAddress::v4(192, 168, 0, 66), 1900),
                            as_bytes(ssdp_reply("http://8.8.8.8/evil.xml")), io.t));  // off-LAN: ignored
    CHECK(!pm.on_ssdp_packet(router, as_bytes(std::string("d1:ad2:id20:xxxxxxxxxxxxxxxxxxxxe1:q4:pinge")), io.t));
    REQUIRE(io.http.size() == 2);
    CHECK_EQ(io.http[0].req.method, std::string("GET"));
    CHECK_EQ(io.http[0].req.url, std::string("http://192.168.0.1:1900/gatedesc.xml"));

    io.reply(1, 200,
             "<root><device><deviceType>urn:schemas-upnp-org:device:MediaRenderer:1</deviceType>"
             "<friendlyName>TV</friendlyName></device></root>");
    CHECK_EQ(io.http.size(), size_t(2));
    io.reply(0, 200, kIgd1Description);
    // The gateway's own description wins immediately.
    REQUIRE(io.http.size() == 3);
    CHECK_EQ(io.http[2].req.method, std::string("POST"));
    CHECK_EQ(io.http[2].req.url, std::string("http://192.168.0.1:1900/ctl/IPConn"));
    CHECK_EQ(io.header(2, "SOAPAction"),
             std::string("\"urn:schemas-upnp-org:service:WANIPConnection:1#GetExternalIPAddress\""));
    CHECK(contains(io.header(2, "Content-Type"), "text/xml"));
    io.reply(2, 200, soap_ok("GetExternalIPAddress", "<NewExternalIPAddress>203.0.113.77</NewExternalIPAddress>"));
    REQUIRE(ev.ips.size() == 1);

    // TCP: 718 conflict on a v1 service -> retry on another external port.
    REQUIRE(io.http.size() == 4);
    CHECK(contains(io.header(3, "SOAPAction"), "#AddPortMapping"));
    CHECK_EQ(io.soap_arg(3, "NewExternalPort"), std::string("51413"));
    CHECK_EQ(io.soap_arg(3, "NewProtocol"), std::string("TCP"));
    CHECK_EQ(io.soap_arg(3, "NewInternalPort"), std::string("51413"));
    CHECK_EQ(io.soap_arg(3, "NewInternalClient"), std::string("192.168.0.10"));
    CHECK_EQ(io.soap_arg(3, "NewEnabled"), std::string("1"));
    CHECK_EQ(io.soap_arg(3, "NewLeaseDuration"), std::string("3600"));
    CHECK_EQ(io.soap_arg(3, "NewRemoteHost"), std::string(""));
    io.reply(3, 500, soap_fault(718, "ConflictInMappingEntry"));
    REQUIRE(io.http.size() == 5);
    std::string alt = io.soap_arg(4, "NewExternalPort");
    u16 alt_port = static_cast<u16>(*parse_uint(alt));
    CHECK(alt_port >= 10000 && alt_port <= 65000);
    io.reply(4, 200, soap_ok("AddPortMapping", ""));

    // UDP: 725 OnlyPermanentLeasesSupported -> lease 0.
    REQUIRE(io.http.size() == 6);
    CHECK_EQ(io.soap_arg(5, "NewProtocol"), std::string("UDP"));
    io.reply(5, 500, soap_fault(725, "OnlyPermanentLeasesSupported"));
    REQUIRE(io.http.size() == 7);
    CHECK_EQ(io.soap_arg(6, "NewLeaseDuration"), std::string("0"));
    io.reply(6, 200, soap_ok("AddPortMapping", ""));

    PortMapStatus st = pm.status();
    CHECK(st.upnp.state == PortMapState::mapped);
    CHECK_EQ(st.upnp.router_name, std::string("TP-LINK Archer C7"));
    CHECK_EQ(st.upnp.router_model, std::string("Archer C7 5.0"));
    CHECK_EQ(st.upnp.router_manufacturer, std::string("TP-LINK"));
    CHECK_EQ(st.upnp.service, std::string(upnp::kWanIp1));
    REQUIRE(st.upnp.mappings.size() == 2);
    CHECK_EQ(st.upnp.mappings[0].external_port, alt_port);
    CHECK_EQ(st.upnp.mappings[1].external_port, u16(51413));
    CHECK(!st.upnp.mappings[1].expires);  // permanent
    CHECK_EQ(st.upnp.external_port, alt_port);
    CHECK_EQ(st.summary, "Port 51413 forwarded via UPnP on TP-LINK Archer C7 (external port " +
                             std::to_string(alt_port) + ")");
    CHECK(!st.external_ip_private);
    REQUIRE(ev.mapped.size() == 2);
    CHECK_EQ(std::get<2>(ev.mapped[0]), alt_port);

    // Permanent mappings are refreshed periodically.
    io.t += Seconds(1199);
    pm.tick(io.t);
    CHECK_EQ(io.http.size(), size_t(7));
    io.t += Seconds(1);
    pm.tick(io.t);
    REQUIRE(io.http.size() == 8);
    CHECK(contains(io.header(7, "SOAPAction"), "#GetExternalIPAddress"));

    // Stop: the refresh is cancelled and both mappings are deleted.
    pm.stop(io.t);
    CHECK(io.http[7].cancelled);
    REQUIRE(io.http.size() == 10);
    CHECK(contains(io.header(8, "SOAPAction"), "#DeletePortMapping"));
    CHECK_EQ(io.soap_arg(8, "NewExternalPort"), alt);
    CHECK_EQ(io.soap_arg(8, "NewProtocol"), std::string("TCP"));
    CHECK_EQ(io.soap_arg(9, "NewExternalPort"), std::string("51413"));
    io.reply(8, 200, soap_ok("DeletePortMapping", ""));
    CHECK(!ev.stopped);
    io.reply(9, 500, soap_fault(714, "NoSuchEntryInArray"));
    CHECK(ev.stopped);
}

TEST(portmap_upnp_igd2_ppp_fallback_add_any_and_double_nat) {
    FakePmIo io;
    io.net.gateway = IpAddress::v4(192, 168, 178, 1);
    io.net.local = IpAddress::v4(192, 168, 178, 20);
    PortMapConfig cfg;
    cfg.enable_natpmp = false;
    PortMapper pm(io, cfg);
    Events ev;
    ev.attach(pm);
    pm.set_ports(6881, 0, io.t);
    pm.start(io.t);
    pm.on_ssdp_packet(Endpoint(IpAddress::v4(192, 168, 178, 1), 1900),
                      as_bytes(ssdp_reply("http://192.168.178.1:49000/igd2desc.xml")), io.t);
    REQUIRE(io.http.size() == 1);
    io.reply(0, 200, kIgd2Description);
    REQUIRE(io.http.size() == 2);
    CHECK_EQ(io.http[1].req.url, std::string("http://192.168.178.1:49000/igd2upnp/control/WANIPConn1"));
    // The IP connection is idle (PPPoE line): no address, so try WANPPPConnection.
    io.reply(1, 200, soap_ok("GetExternalIPAddress", "<NewExternalIPAddress></NewExternalIPAddress>"));
    REQUIRE(io.http.size() == 3);
    CHECK_EQ(io.http[2].req.url, std::string("http://192.168.178.1:49000/igd2upnp/control/WANPPPConn1"));
    CHECK(contains(io.header(2, "SOAPAction"), "WANPPPConnection:1#GetExternalIPAddress"));
    // The router itself sits behind carrier-grade NAT.
    io.reply(2, 200, soap_ok("GetExternalIPAddress", "<NewExternalIPAddress>100.64.12.34</NewExternalIPAddress>"));
    CHECK(ev.ips.empty());  // not a public address
    REQUIRE(io.http.size() == 4);
    CHECK(contains(io.header(3, "SOAPAction"), "WANPPPConnection:1#AddPortMapping"));
    io.reply(3, 200, soap_ok("AddPortMapping", ""));
    PortMapStatus st = pm.status();
    CHECK(st.upnp.state == PortMapState::mapped);
    CHECK(st.external_ip_private);
    CHECK(contains(st.summary, "Port 6881 forwarded via UPnP on FRITZ!Box 7590 & Co"));
    CHECK(contains(st.summary, "double NAT"));

    // On a WANIPConnection:2 service a conflict uses AddAnyPortMapping.
    FakePmIo io2;
    io2.net = io.net;
    PortMapper pm2(io2, cfg);
    Events ev2;
    ev2.attach(pm2);
    pm2.set_ports(6881, 0, io2.t);
    pm2.start(io2.t);
    pm2.on_ssdp_packet(Endpoint(IpAddress::v4(192, 168, 178, 1), 1900),
                       as_bytes(ssdp_reply("http://192.168.178.1:49000/igd2desc.xml")), io2.t);
    io2.reply(0, 200, kIgd2Description);
    io2.reply(1, 200, soap_ok("GetExternalIPAddress", "<NewExternalIPAddress>198.51.100.4</NewExternalIPAddress>"));
    REQUIRE(io2.http.size() == 3);
    CHECK(contains(io2.header(2, "SOAPAction"), "WANIPConnection:2#AddPortMapping"));
    io2.reply(2, 500, soap_fault(718, "ConflictInMappingEntry"));
    REQUIRE(io2.http.size() == 4);
    CHECK(contains(io2.header(3, "SOAPAction"), "#AddAnyPortMapping"));
    io2.reply(3, 200, soap_ok("AddAnyPortMapping", "<NewReservedPort>40001</NewReservedPort>"));
    CHECK_EQ(pm2.status().upnp.external_port, u16(40001));
    REQUIRE(ev2.mapped.size() == 1);
    CHECK_EQ(std::get<2>(ev2.mapped[0]), u16(40001));
    REQUIRE(ev2.ips.size() == 1);
    CHECK_EQ(ev2.ips[0].to_string(), std::string("198.51.100.4"));
}

TEST(portmap_upnp_refused_and_port_change) {
    FakePmIo io;
    io.net.gateway = IpAddress::v4(192, 168, 0, 1);
    io.net.local = IpAddress::v4(192, 168, 0, 10);
    PortMapConfig cfg;
    cfg.enable_natpmp = false;
    PortMapper pm(io, cfg);
    pm.set_ports(51413, 51413, io.t);
    pm.start(io.t);
    pm.on_ssdp_packet(Endpoint(IpAddress::v4(192, 168, 0, 1), 1900),
                      as_bytes(ssdp_reply("http://192.168.0.1:1900/gatedesc.xml")), io.t);
    io.reply(0, 200, kIgd1Description);
    io.reply(1, 200, soap_ok("GetExternalIPAddress", "<NewExternalIPAddress>203.0.113.77</NewExternalIPAddress>"));
    io.reply(2, 500, soap_fault(606, "Action not authorized"));
    io.reply(3, 500, soap_fault(606, "Action not authorized"));
    PortMapStatus st = pm.status();
    CHECK(st.upnp.state == PortMapState::failed);
    CHECK(starts_with(st.summary, "Router refused mapping: 606 not authorized"));
    CHECK(!st.any_mapped);

    // Retry after the retry interval rediscovers.
    size_t ssdp_before = io.ssdp.size();
    io.t += Seconds(600);
    pm.tick(io.t);
    CHECK(io.ssdp.size() > ssdp_before);

    // A port change on a working mapping deletes the old one and maps the new port.
    FakePmIo io2;
    io2.net = io.net;
    PortMapper pm2(io2, cfg);
    pm2.set_ports(6881, 0, io2.t);
    pm2.start(io2.t);
    pm2.on_ssdp_packet(Endpoint(IpAddress::v4(192, 168, 0, 1), 1900),
                       as_bytes(ssdp_reply("http://192.168.0.1:1900/gatedesc.xml")), io2.t);
    io2.reply(0, 200, kIgd1Description);
    io2.reply(1, 200, soap_ok("GetExternalIPAddress", "<NewExternalIPAddress>203.0.113.77</NewExternalIPAddress>"));
    io2.reply(2, 200, soap_ok("AddPortMapping", ""));
    CHECK(pm2.status().upnp.state == PortMapState::mapped);
    pm2.set_ports(7000, 0, io2.t);
    REQUIRE(io2.http.size() == 5);
    CHECK(contains(io2.header(3, "SOAPAction"), "#DeletePortMapping"));
    CHECK_EQ(io2.soap_arg(3, "NewExternalPort"), std::string("6881"));
    CHECK(contains(io2.header(4, "SOAPAction"), "#AddPortMapping"));
    CHECK_EQ(io2.soap_arg(4, "NewExternalPort"), std::string("7000"));
}
