#include "desktop/desktop_policy.hpp"

#include <cctype>
#include <cstdint>
#include <exception>
#include <fstream>
#include <iterator>
#include <optional>
#include <string>
#include <system_error>
#include <utility>

#include <nlohmann/json.hpp>

#include "core/atomic_file.hpp"

namespace sentinel::desktop {
namespace {

using nlohmann::json;

constexpr int kMinWindowWidth = 800;
constexpr int kMinWindowHeight = 600;
constexpr int kMaxWindowDimension = 20000;
constexpr std::size_t kMaxExternalUrlLength = 4096;

bool is_control_or_space(unsigned char ch) { return ch <= 0x20U || ch == 0x7FU; }

bool valid_scheme_char(unsigned char ch, bool first) {
  if (std::isalpha(ch) != 0) {
    return true;
  }
  if (first) {
    return false;
  }
  return std::isdigit(ch) != 0 || ch == '+' || ch == '-' || ch == '.';
}

std::string lowercase_ascii(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  for (const char ch : text) {
    const auto byte = static_cast<unsigned char>(ch);
    out.push_back(static_cast<char>(std::tolower(byte)));
  }
  return out;
}

// Returns the scheme lowercased and the offset of the character after ':', or
// nullopt when the scheme is malformed.
std::optional<std::pair<std::string, std::size_t>> parse_scheme(std::string_view url) {
  if (url.empty() || std::isalpha(static_cast<unsigned char>(url.front())) == 0) {
    return std::nullopt;
  }
  for (std::size_t i = 0; i < url.size(); ++i) {
    const auto ch = static_cast<unsigned char>(url[i]);
    if (ch == ':') {
      if (i == 0) {
        return std::nullopt;
      }
      return std::make_pair(lowercase_ascii(url.substr(0, i)), i + 1);
    }
    if (!valid_scheme_char(ch, i == 0)) {
      return std::nullopt;
    }
  }
  return std::nullopt;
}

std::string_view authority_of(std::string_view url, std::size_t authority_start) {
  if (authority_start >= url.size()) {
    return {};
  }
  const std::size_t end = url.find_first_of("/?#", authority_start);
  return end == std::string_view::npos ? url.substr(authority_start)
                                       : url.substr(authority_start, end - authority_start);
}

bool valid_http_authority(std::string_view authority) {
  if (authority.empty() || authority.find('@') != std::string_view::npos ||
      authority.find('\\') != std::string_view::npos) {
    return false;
  }
  std::string_view host = authority;
  std::string_view port;
  bool has_port = false;
  if (host.front() == '[') {
    const std::size_t close = host.find(']');
    if (close == std::string_view::npos || close == 1) {
      return false;
    }
    for (std::size_t i = 1; i < close; ++i) {
      const auto ch = static_cast<unsigned char>(host[i]);
      if (std::isxdigit(ch) == 0 && ch != ':' && ch != '.') {
        return false;
      }
    }
    if (close + 1 < host.size()) {
      if (host[close + 1] != ':') {
        return false;
      }
      has_port = true;
      port = host.substr(close + 2);
    }
    host = host.substr(0, close + 1);
  } else {
    const std::size_t colon = host.rfind(':');
    if (colon != std::string_view::npos) {
      if (host.find(':') != colon) {
        return false;  // unbracketed IPv6
      }
      has_port = true;
      port = host.substr(colon + 1);
      host = host.substr(0, colon);
    }
  }
  if (host.empty()) {
    return false;
  }
  if (host.front() == '[') {
    // Bracketed IPv6 validated above.
  } else {
    bool has_alnum = false;
    for (const char ch : host) {
      const auto byte = static_cast<unsigned char>(ch);
      if (std::isalnum(byte) != 0) {
        has_alnum = true;
        continue;
      }
      if (ch != '-' && ch != '.' && ch != '_') {
        return false;
      }
    }
    if (!has_alnum || host.front() == '.' || host.back() == '.' ||
        host.find("..") != std::string_view::npos) {
      return false;
    }
  }
  if (has_port) {
    if (port.empty() || port.size() > 5U) {
      return false;
    }
    unsigned value = 0;
    for (const char ch : port) {
      if (std::isdigit(static_cast<unsigned char>(ch)) == 0) {
        return false;
      }
      value = value * 10U + static_cast<unsigned>(ch - '0');
    }
    if (value == 0 || value > 65535U) {
      return false;
    }
  }
  return true;
}

bool valid_mailto(std::string_view target) {
  if (target.empty() || target.size() > kMaxExternalUrlLength) {
    return false;
  }
  const std::size_t query = target.find('?');
  const std::string_view address =
      query == std::string_view::npos ? target : target.substr(0, query);
  const std::size_t at = address.find('@');
  if (at == std::string_view::npos || at == 0 || at + 1 >= address.size() ||
      address.find('@', at + 1) != std::string_view::npos) {
    return false;
  }
  for (const char ch : address) {
    const auto byte = static_cast<unsigned char>(ch);
    if (is_control_or_space(byte) || ch == '<' || ch == '>' || ch == '"') {
      return false;
    }
  }
  return true;
}

}  // namespace

std::string compute_origin(std::string_view url) {
  if (url.empty() || url.size() > kMaxExternalUrlLength) {
    return {};
  }
  for (const char ch : url) {
    if (is_control_or_space(static_cast<unsigned char>(ch))) {
      return {};
    }
  }
  const auto scheme_end = url.find("://");
  if (scheme_end == std::string_view::npos) {
    return {};
  }
  const auto scheme = parse_scheme(url.substr(0, scheme_end + 1));
  if (!scheme.has_value() || scheme->second != scheme_end + 1) {
    return {};
  }
  const std::size_t authority_start = scheme_end + 3;
  const std::string_view authority = authority_of(url, authority_start);
  if (authority.empty()) {
    return {};
  }
  std::string origin = scheme->first + "://" + lowercase_ascii(authority);
  return origin;
}

bool same_origin(std::string_view origin, std::string_view uri) {
  const std::string canonical = compute_origin(origin);
  if (canonical.empty() || uri.size() > kMaxExternalUrlLength) {
    return false;
  }
  const std::string uri_origin = compute_origin(uri);
  return !uri_origin.empty() && uri_origin == canonical;
}

bool is_guard_url(std::string_view origin, std::string_view url) {
  if (!same_origin(origin, url)) {
    return false;
  }
  const std::size_t scheme_end = url.find("://");
  if (scheme_end == std::string_view::npos) {
    return false;
  }
  const std::size_t authority_start = scheme_end + 3;
  const std::size_t path_start = url.find_first_of("/?#", authority_start);
  if (path_start == std::string_view::npos) {
    return false;
  }
  const std::string_view remainder = url.substr(path_start);
  return remainder == "/guard" || remainder.rfind("/guard/", 0) == 0 ||
         remainder.rfind("/guard?", 0) == 0 || remainder.rfind("/guard#", 0) == 0;
}

bool is_safe_external_url(std::string_view url) {
  if (url.empty() || url.size() > kMaxExternalUrlLength) {
    return false;
  }
  for (const char ch : url) {
    if (is_control_or_space(static_cast<unsigned char>(ch))) {
      return false;
    }
  }
  const auto scheme = parse_scheme(url);
  if (!scheme.has_value()) {
    return false;
  }
  const std::string& name = scheme->first;
  const std::string_view rest = url.substr(scheme->second);
  if (name == "http" || name == "https") {
    if (rest.size() < 2U || rest.substr(0, 2) != "//") {
      return false;
    }
    const std::string_view authority = authority_of(url, scheme->second + 2);
    return valid_http_authority(authority);
  }
  if (name == "mailto") {
    return valid_mailto(rest);
  }
  return false;
}

std::optional<WindowSettings> parse_window_settings_json(std::string_view json_text) {
  if (json_text.empty()) {
    return std::nullopt;
  }
  try {
    const json root = json::parse(json_text.begin(), json_text.end());
    if (!root.is_object() || !root.contains("window") || !root.at("window").is_object()) {
      return std::nullopt;
    }
    const json& window = root.at("window");
    for (const char* key : {"x", "y", "width", "height"}) {
      if (!window.contains(key) || !window.at(key).is_number_integer()) {
        return std::nullopt;
      }
    }
    if (window.contains("maximized") && !window.at("maximized").is_boolean()) {
      return std::nullopt;
    }
    const int x = window.at("x").get<int>();
    const int y = window.at("y").get<int>();
    const int width = window.at("width").get<int>();
    const int height = window.at("height").get<int>();
    if (width < kMinWindowWidth || height < kMinWindowHeight ||
        width > kMaxWindowDimension || height > kMaxWindowDimension) {
      return std::nullopt;
    }
    WindowSettings settings;
    settings.x = x;
    settings.y = y;
    settings.width = width;
    settings.height = height;
    settings.maximized = window.value("maximized", false);
    return settings;
  } catch (const std::exception&) {
    return std::nullopt;
  }
}

std::string merge_window_settings_json(std::string_view existing_json,
                                       const WindowSettings& settings) {
  json root = json::object();
  if (!existing_json.empty()) {
    try {
      const json parsed = json::parse(existing_json.begin(), existing_json.end());
      if (parsed.is_object()) {
        root = parsed;
      }
    } catch (const std::exception&) {
    }
  }
  root["window"] = {{"x", settings.x},
                    {"y", settings.y},
                    {"width", settings.width},
                    {"height", settings.height},
                    {"maximized", settings.maximized}};
  return root.dump(2) + "\n";
}

std::optional<WindowSettings> read_window_settings_file(const std::filesystem::path& path) {
  std::ifstream input(path, std::ios::binary);
  if (!input) {
    return std::nullopt;
  }
  const std::string text((std::istreambuf_iterator<char>(input)),
                         std::istreambuf_iterator<char>());
  return parse_window_settings_json(text);
}

core::Status save_window_settings_file(const std::filesystem::path& path,
                                       const WindowSettings& settings) {
  if (path.empty()) {
    return core::Status::error(core::ErrorCode::invalid_argument,
                               "window settings path must not be empty", "desktop_policy");
  }
  if (settings.width < kMinWindowWidth || settings.height < kMinWindowHeight ||
      settings.width > kMaxWindowDimension || settings.height > kMaxWindowDimension) {
    return core::Status::error(core::ErrorCode::invalid_argument,
                               "window settings dimensions are out of range", "desktop_policy");
  }
  std::string existing;
  {
    std::ifstream input(path, std::ios::binary);
    if (input) {
      existing.assign((std::istreambuf_iterator<char>(input)),
                      std::istreambuf_iterator<char>());
    }
  }
  const std::string text = merge_window_settings_json(existing, settings);
  return core::write_file_atomic(path, text, /*owner_only=*/true);
}

}  // namespace sentinel::desktop
