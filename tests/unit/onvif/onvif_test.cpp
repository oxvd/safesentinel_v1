#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#endif

#include "onvif/onvif.hpp"

#include <gtest/gtest.h>

#include <array>
#include <chrono>
#include <cstdint>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
using SocketLength = int;
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
using SocketLength = socklen_t;
#endif

namespace {

using sentinel::core::ErrorCode;
using sentinel::onvif::build_probe_message;
using sentinel::onvif::build_wsse_header;
using sentinel::onvif::DiscoveredDevice;
using sentinel::onvif::discover;
using sentinel::onvif::OnvifDiscoveryOptions;
using sentinel::onvif::OnvifHttpResult;
using sentinel::onvif::parse_discovery_response;
using sentinel::onvif::probe_device;
using sentinel::onvif::sha1_hex;

bool ends_with(const std::string& value, const std::string& suffix) {
  return value.size() >= suffix.size() &&
         value.compare(value.size() - suffix.size(), suffix.size(), suffix) == 0;
}

std::string sample_probe_match() {
  return R"XML(<?xml version="1.0" encoding="UTF-8"?>
<e:Envelope xmlns:e="http://www.w3.org/2003/05/soap-envelope"
            xmlns:w="http://schemas.xmlsoap.org/ws/2004/08/addressing"
            xmlns:d="http://schemas.xmlsoap.org/ws/2005/04/discovery">
  <e:Body>
    <d:ProbeMatches>
      <d:ProbeMatch>
        <w:EndpointReference><w:Address>urn:uuid:11111111-2222-3333-4444-555555555555</w:Address></w:EndpointReference>
        <d:Types>dn:NetworkVideoTransmitter tds:Device</d:Types>
        <d:Scopes>onvif://www.onvif.org/name/Front%20Gate onvif://www.onvif.org/location/Warehouse onvif://www.onvif.org/type/video_encoder</d:Scopes>
        <d:XAddrs>http://192.168.1.50/onvif/device_service http://[fe80::1]/onvif/device_service</d:XAddrs>
        <d:MetadataVersion>1</d:MetadataVersion>
      </d:ProbeMatch>
    </d:ProbeMatches>
  </e:Body>
</e:Envelope>)XML";
}

TEST(OnvifTest, Sha1Base64AndWsseDigest) {
  EXPECT_EQ(sha1_hex("abc"), "a9993e364706816aba3e25717850c26c9cd0d89d");
  EXPECT_EQ(sha1_hex(""), "da39a3ee5e6b4b0d3255bfef95601890afd80709");
  EXPECT_EQ(sentinel::onvif::base64_encode("hello"), "aGVsbG8=");
  EXPECT_EQ(sentinel::onvif::base64_encode("f"), "Zg==");
  EXPECT_EQ(sentinel::onvif::base64_encode("fo"), "Zm8=");

  const std::array<std::uint8_t, 4> nonce{1, 2, 3, 4};
  const std::string header =
      build_wsse_header("admin", "secret", nonce, "2026-01-01T00:00:00.000Z");
  EXPECT_NE(header.find("<wsse:Username>admin</wsse:Username>"), std::string::npos);
  EXPECT_NE(header.find(">33q8pPaeUKf2cuYDM5qx9fD8rUQ=</wsse:Password>"), std::string::npos);
  EXPECT_NE(header.find(">AQIDBA==</wsse:Nonce>"), std::string::npos);
  EXPECT_NE(header.find("<wsu:Created>2026-01-01T00:00:00.000Z</wsu:Created>"),
            std::string::npos);
  EXPECT_EQ(header.find("secret"), std::string::npos);
}

TEST(OnvifTest, ParsesDiscoveryProbeMatchAndBuildsProbe) {
  const std::vector<DiscoveredDevice> devices = parse_discovery_response(sample_probe_match());
  ASSERT_EQ(devices.size(), 1U);
  EXPECT_EQ(devices[0].endpoint_reference, "urn:uuid:11111111-2222-3333-4444-555555555555");
  EXPECT_EQ(devices[0].xaddr, "http://192.168.1.50/onvif/device_service");
  ASSERT_EQ(devices[0].xaddrs.size(), 2U);
  EXPECT_EQ(devices[0].name, "Front Gate");
  EXPECT_EQ(devices[0].location, "Warehouse");
  EXPECT_NE(devices[0].types.find("NetworkVideoTransmitter"), std::string::npos);
  ASSERT_EQ(devices[0].scopes.size(), 3U);

  EXPECT_EQ(parse_discovery_response("not xml").size(), 0U);
  const std::string probe = build_probe_message("uuid:test-123");
  EXPECT_NE(probe.find("<w:MessageID>uuid:test-123</w:MessageID>"), std::string::npos);
  EXPECT_NE(probe.find("dn:NetworkVideoTransmitter"), std::string::npos);
  EXPECT_NE(probe.find("discovery/Probe"), std::string::npos);
}

TEST(OnvifTest, DiscoverySocketCollectsLoopbackProbeMatch) {
#ifdef _WIN32
  WSADATA winsock{};
  ASSERT_EQ(WSAStartup(MAKEWORD(2, 2), &winsock), 0);
  SOCKET server = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  ASSERT_NE(server, INVALID_SOCKET);
#else
  const int server = ::socket(AF_INET, SOCK_DGRAM, 0);
  ASSERT_GE(server, 0);
#endif
  sockaddr_in local{};
  local.sin_family = AF_INET;
  local.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  local.sin_port = 0;
  ASSERT_EQ(::bind(server, reinterpret_cast<sockaddr*>(&local),
                   static_cast<SocketLength>(sizeof(local))),
            0);
  SocketLength local_length = static_cast<SocketLength>(sizeof(local));
  ASSERT_EQ(::getsockname(server, reinterpret_cast<sockaddr*>(&local), &local_length), 0);
  const int port = ntohs(local.sin_port);
  ASSERT_GT(port, 0);

  std::thread responder([server] {
    char buffer[4096];
    sockaddr_in from{};
    SocketLength from_length = static_cast<SocketLength>(sizeof(from));
    const int received = static_cast<int>(::recvfrom(
        server, buffer, static_cast<int>(sizeof(buffer)), 0,
        reinterpret_cast<sockaddr*>(&from), &from_length));
    if (received > 0) {
      const std::string response = sample_probe_match();
      (void)::sendto(server, response.data(), static_cast<int>(response.size()), 0,
                     reinterpret_cast<sockaddr*>(&from), from_length);
    }
  });

  OnvifDiscoveryOptions options;
  options.timeout_ms = 1000;
  options.target_address = "127.0.0.1";
  options.target_port = port;
  const auto devices = discover(options);
  responder.join();
#ifdef _WIN32
  closesocket(server);
#else
  ::close(server);
#endif
  ASSERT_TRUE(devices.ok()) << devices.error().describe();
  ASSERT_EQ(devices.value().size(), 1U);
  EXPECT_EQ(devices.value()[0].xaddr, "http://192.168.1.50/onvif/device_service");
  EXPECT_EQ(devices.value()[0].name, "Front Gate");
}

TEST(OnvifTest, ProbesDeviceProfilesAndStripsUriCredentials) {
  struct Request {
    std::string url;
    std::string action;
    std::string body;
  };
  std::vector<Request> requests;
  const auto http = [&requests](const std::string& url, const std::string& action,
                                const std::string& body,
                                int timeout_ms) -> OnvifHttpResult {
    (void)timeout_ms;
    requests.push_back(Request{url, action, body});
    OnvifHttpResult result;
    result.transport_ok = true;
    result.status = 200;
    if (ends_with(action, "/GetCapabilities")) {
      result.body =
          R"XML(<s:Envelope xmlns:s="http://www.w3.org/2003/05/soap-envelope" xmlns:tds="http://www.onvif.org/ver10/device/wsdl" xmlns:tt="http://www.onvif.org/ver10/schema"><s:Body><tds:GetCapabilitiesResponse><tds:Capabilities><tt:Media><tt:XAddr>http://192.168.1.50/onvif/Media</tt:XAddr></tt:Media></tds:Capabilities></tds:GetCapabilitiesResponse></s:Body></s:Envelope>)XML";
    } else if (ends_with(action, "/GetDeviceInformation")) {
      result.body =
          R"XML(<s:Envelope xmlns:s="http://www.w3.org/2003/05/soap-envelope" xmlns:tds="http://www.onvif.org/ver10/device/wsdl"><s:Body><tds:GetDeviceInformationResponse><tds:Manufacturer>Acme</tds:Manufacturer><tds:Model>Cam-100</tds:Model><tds:FirmwareVersion>1.2.3</tds:FirmwareVersion><tds:SerialNumber>SN-42</tds:SerialNumber><tds:HardwareId>HW-1</tds:HardwareId></tds:GetDeviceInformationResponse></s:Body></s:Envelope>)XML";
    } else if (ends_with(action, "/GetProfiles")) {
      result.body =
          R"XML(<s:Envelope xmlns:s="http://www.w3.org/2003/05/soap-envelope" xmlns:trt="http://www.onvif.org/ver10/media/wsdl" xmlns:tt="http://www.onvif.org/ver10/schema"><s:Body><trt:GetProfilesResponse><trt:Profiles token="p1" fixed="true"><tt:Name>main</tt:Name><tt:VideoEncoderConfiguration><tt:Resolution><tt:Width>1920</tt:Width><tt:Height>1080</tt:Height></tt:Resolution><tt:RateControl><tt:FrameRateLimit>25</tt:FrameRateLimit></tt:RateControl></tt:VideoEncoderConfiguration></trt:Profiles><trt:Profiles token="p2" fixed="true"><tt:Name>sub</tt:Name><tt:VideoEncoderConfiguration><tt:Resolution><tt:Width>640</tt:Width><tt:Height>360</tt:Height></tt:Resolution><tt:RateControl><tt:FrameRateLimit>15</tt:FrameRateLimit></tt:RateControl></tt:VideoEncoderConfiguration></trt:Profiles></trt:GetProfilesResponse></s:Body></s:Envelope>)XML";
    } else if (ends_with(action, "/GetStreamUri")) {
      const bool sub = body.find(">p2<") != std::string::npos;
      result.body =
          "<s:Envelope xmlns:s=\"http://www.w3.org/2003/05/soap-envelope\" "
          "xmlns:trt=\"http://www.onvif.org/ver10/media/wsdl\" "
          "xmlns:tt=\"http://www.onvif.org/ver10/schema\"><s:Body>"
          "<trt:GetStreamUriResponse><trt:GetStreamUriResult><tt:MediaUri><tt:Uri>" +
          std::string(sub ? "rtsp://admin:secret@192.168.1.50:554/Streaming/Channels/102"
                          : "rtsp://admin:secret@192.168.1.50:554/Streaming/Channels/101") +
          "</tt:Uri></tt:MediaUri></trt:GetStreamUriResult></trt:GetStreamUriResponse>"
          "</s:Body></s:Envelope>";
    }
    return result;
  };

  const auto result = probe_device("192.168.1.50", "admin", "secret", "", 5000, http);
  ASSERT_TRUE(result.ok()) << result.error().describe();
  EXPECT_EQ(result.value().device_url, "http://192.168.1.50/onvif/device_service");
  EXPECT_EQ(result.value().media_service_url, "http://192.168.1.50/onvif/Media");
  EXPECT_EQ(result.value().info.manufacturer, "Acme");
  EXPECT_EQ(result.value().info.model, "Cam-100");
  EXPECT_EQ(result.value().info.firmware_version, "1.2.3");
  EXPECT_EQ(result.value().info.serial_number, "SN-42");
  EXPECT_EQ(result.value().info.hardware_id, "HW-1");
  ASSERT_EQ(result.value().profiles.size(), 2U);
  EXPECT_EQ(result.value().profiles[0].token, "p1");
  EXPECT_EQ(result.value().profiles[0].name, "main");
  EXPECT_EQ(result.value().profiles[0].width, 1920);
  EXPECT_EQ(result.value().profiles[0].height, 1080);
  EXPECT_DOUBLE_EQ(result.value().profiles[0].fps, 25.0);
  EXPECT_EQ(result.value().profiles[0].stream_uri,
            "rtsp://192.168.1.50:554/Streaming/Channels/101");
  EXPECT_EQ(result.value().profiles[1].token, "p2");
  EXPECT_EQ(result.value().profiles[1].width, 640);
  EXPECT_EQ(result.value().profiles[1].stream_uri,
            "rtsp://192.168.1.50:554/Streaming/Channels/102");
  EXPECT_EQ(result.value().profiles[1].stream_uri.find("secret"), std::string::npos);

  ASSERT_EQ(requests.size(), 5U);
  EXPECT_EQ(requests[0].url, "http://192.168.1.50/onvif/device_service");
  EXPECT_EQ(requests[0].action, "http://www.onvif.org/ver10/device/wsdl/GetCapabilities");
  EXPECT_EQ(requests[2].url, "http://192.168.1.50/onvif/Media");
  EXPECT_EQ(requests[2].action, "http://www.onvif.org/ver10/media/wsdl/GetProfiles");
  EXPECT_EQ(requests[3].url, "http://192.168.1.50/onvif/Media");
  for (const Request& request : requests) {
    EXPECT_NE(request.body.find("<wsse:Username>admin</wsse:Username>"), std::string::npos);
    EXPECT_NE(request.body.find("PasswordDigest"), std::string::npos);
    EXPECT_EQ(request.body.find(">secret<"), std::string::npos);
  }

  // Selecting a single profile token avoids fetching other stream URIs.
  requests.clear();
  const auto selected = probe_device("192.168.1.50", "admin", "secret", "p2", 5000, http);
  ASSERT_TRUE(selected.ok()) << selected.error().describe();
  ASSERT_EQ(selected.value().profiles.size(), 1U);
  EXPECT_EQ(selected.value().profiles[0].token, "p2");
  ASSERT_EQ(requests.size(), 4U);
  EXPECT_NE(requests.back().body.find(">p2<"), std::string::npos);

  const auto missing_profile =
      probe_device("192.168.1.50", "admin", "secret", "missing", 5000, http);
  ASSERT_FALSE(missing_profile.ok());
  EXPECT_EQ(missing_profile.error().code, ErrorCode::not_found);
}

TEST(OnvifTest, ProbeReportsAuthFaultsAndInvalidUrls) {
  const auto unauthorized_http = [](const std::string&, const std::string&, const std::string&,
                                    int) {
    OnvifHttpResult result;
    result.transport_ok = true;
    result.status = 401;
    return result;
  };
  const auto unauthorized =
      probe_device("http://192.168.1.50/onvif/device_service", "admin", "bad", "", 1000,
                   unauthorized_http);
  ASSERT_FALSE(unauthorized.ok());
  EXPECT_EQ(unauthorized.error().code, ErrorCode::unauthorized);
  EXPECT_NE(unauthorized.error().message.find("authentication failed"), std::string::npos);

  const auto fault_http = [](const std::string&, const std::string&, const std::string&, int) {
    OnvifHttpResult result;
    result.transport_ok = true;
    result.status = 500;
    result.body =
        R"XML(<s:Envelope xmlns:s="http://www.w3.org/2003/05/soap-envelope"><s:Body><s:Fault><s:Reason><s:Text xml:lang="en">Sender not Authorized</s:Text></s:Reason></s:Fault></s:Body></s:Envelope>)XML";
    return result;
  };
  const auto fault = probe_device("http://192.168.1.50/onvif/device_service", "admin", "bad", "",
                                  1000, fault_http);
  ASSERT_FALSE(fault.ok());
  EXPECT_NE(fault.error().message.find("Sender not Authorized"), std::string::npos);

  const auto unreachable_http = [](const std::string&, const std::string&, const std::string&,
                                   int) {
    OnvifHttpResult result;
    result.transport_ok = false;
    result.error = "connection refused";
    return result;
  };
  const auto unreachable = probe_device("http://127.0.0.1:9/onvif/device_service", "", "", "",
                                        500, unreachable_http);
  ASSERT_FALSE(unreachable.ok());
  EXPECT_EQ(unreachable.error().code, ErrorCode::io_error);
  EXPECT_NE(unreachable.error().message.find("connection refused"), std::string::npos);

  EXPECT_EQ(probe_device("ftp://host/device", "", "", "", 500, fault_http).error().code,
            ErrorCode::invalid_argument);
  EXPECT_EQ(probe_device("http://admin:pw@host/onvif/device_service", "", "", "", 500,
                         fault_http)
                .error()
                .code,
            ErrorCode::invalid_argument);

  const auto empty_profiles_http = [](const std::string&, const std::string& action,
                                      const std::string&, int) {
    OnvifHttpResult result;
    result.transport_ok = true;
    result.status = 200;
    if (ends_with(action, "/GetCapabilities")) {
      result.body =
          R"XML(<s:Envelope xmlns:s="http://www.w3.org/2003/05/soap-envelope"><s:Body><tds:GetCapabilitiesResponse><tt:Media><tt:XAddr>http://dev/onvif/Media</tt:XAddr></tt:Media></tds:GetCapabilitiesResponse></s:Body></s:Envelope>)XML";
    } else if (ends_with(action, "/GetDeviceInformation")) {
      result.body =
          R"XML(<s:Envelope xmlns:s="http://www.w3.org/2003/05/soap-envelope"><s:Body><tds:GetDeviceInformationResponse/></s:Body></s:Envelope>)XML";
    } else {
      result.body =
          R"XML(<s:Envelope xmlns:s="http://www.w3.org/2003/05/soap-envelope"><s:Body><trt:GetProfilesResponse/></s:Body></s:Envelope>)XML";
    }
    return result;
  };
  const auto no_profiles =
      probe_device("http://dev/onvif/device_service", "", "", "", 500, empty_profiles_http);
  ASSERT_FALSE(no_profiles.ok());
  EXPECT_EQ(no_profiles.error().code, ErrorCode::parse_error);
}

}  // namespace
