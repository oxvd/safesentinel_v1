#pragma once

#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "core/result.hpp"

namespace sentinel::onvif {

struct DiscoveredDevice {
  std::string endpoint_reference;
  std::string xaddr;  // first http(s) device service URL
  std::vector<std::string> xaddrs;
  std::string name;
  std::string location;
  std::string types;
  std::vector<std::string> scopes;
};

struct OnvifProfile {
  std::string token;
  std::string name;
  int width = 0;
  int height = 0;
  double fps = 0.0;
  std::string stream_uri;  // credentials stripped; caller adds userinfo locally
};

struct OnvifDeviceInfo {
  std::string manufacturer;
  std::string model;
  std::string firmware_version;
  std::string serial_number;
  std::string hardware_id;
};

struct OnvifProbeResult {
  std::string device_url;
  std::string media_service_url;
  OnvifDeviceInfo info;
  std::vector<OnvifProfile> profiles;
};

struct OnvifHttpResult {
  bool transport_ok = false;
  int status = 0;
  std::string body;
  std::string error;
};

using OnvifHttpPost = std::function<OnvifHttpResult(
    const std::string& url, const std::string& soap_action, const std::string& body,
    int timeout_ms)>;

struct OnvifDiscoveryOptions {
  int timeout_ms = 2000;
  std::string target_address = "239.255.255.250";
  int target_port = 3702;
  int max_devices = 32;
};

// Sends a WS-Discovery Probe over UDP and collects ProbeMatch responses.
// `target_address`/`target_port` default to the ONVIF multicast group and can
// be overridden for tests/rigs.
core::Result<std::vector<DiscoveredDevice>> discover(const OnvifDiscoveryOptions& options = {});

// Pure helpers exposed for tests.
std::vector<DiscoveredDevice> parse_discovery_response(std::string_view xml);
std::string build_probe_message(std::string_view message_id);
std::string build_wsse_header(std::string_view username, std::string_view password,
                              std::span<const std::uint8_t> nonce,
                              std::string_view created_utc);
std::string base64_encode(std::string_view bytes);
std::string sha1_hex(std::string_view bytes);

// Probes an ONVIF device: GetCapabilities -> GetDeviceInformation (best
// effort) -> GetProfiles -> GetStreamUri per profile (or only profile_token).
// Uses WS-Security UsernameToken digest. `http_post` may be injected for tests.
core::Result<OnvifProbeResult> probe_device(const std::string& device_url,
                                            const std::string& username,
                                            const std::string& password,
                                            const std::string& profile_token,
                                            int timeout_ms,
                                            const OnvifHttpPost& http_post = {});

}  // namespace sentinel::onvif
