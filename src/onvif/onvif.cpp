#include "onvif/onvif.hpp"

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

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "alert/http_client.hpp"
#include "core/crypto.hpp"
#include "core/redact.hpp"
#include "core/time.hpp"

#ifdef _WIN32
using SocketLength = int;
#else
#include <arpa/inet.h>
#include <cerrno>
#include <netinet/in.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>
using SocketLength = socklen_t;
#endif

namespace sentinel::onvif {
namespace {

using core::Error;
using core::ErrorCode;

// --- Small text/XML helpers -------------------------------------------------

bool starts_with(std::string_view text, std::string_view prefix) {
  return text.size() >= prefix.size() && text.substr(0, prefix.size()) == prefix;
}

bool is_space(char ch) {
  return ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n';
}

std::string trim_copy(std::string_view text) {
  while (!text.empty() && is_space(text.front())) {
    text.remove_prefix(1);
  }
  while (!text.empty() && is_space(text.back())) {
    text.remove_suffix(1);
  }
  return std::string(text);
}

std::vector<std::string> split_whitespace(std::string_view text) {
  std::vector<std::string> parts;
  std::size_t pos = 0;
  while (pos < text.size()) {
    while (pos < text.size() && is_space(text[pos])) {
      ++pos;
    }
    const std::size_t start = pos;
    while (pos < text.size() && !is_space(text[pos])) {
      ++pos;
    }
    if (pos > start) {
      parts.emplace_back(text.substr(start, pos - start));
    }
  }
  return parts;
}

int hex_value(char ch) {
  if (ch >= '0' && ch <= '9') {
    return ch - '0';
  }
  if (ch >= 'a' && ch <= 'f') {
    return ch - 'a' + 10;
  }
  if (ch >= 'A' && ch <= 'F') {
    return ch - 'A' + 10;
  }
  return -1;
}

std::string xml_unescape(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  for (std::size_t i = 0; i < text.size();) {
    if (text[i] != '&') {
      out.push_back(text[i++]);
      continue;
    }
    const std::size_t semi = text.find(';', i + 1);
    if (semi == std::string_view::npos || semi - i > 12) {
      out.push_back(text[i++]);
      continue;
    }
    const std::string_view entity = text.substr(i + 1, semi - i - 1);
    if (entity == "amp") {
      out.push_back('&');
    } else if (entity == "lt") {
      out.push_back('<');
    } else if (entity == "gt") {
      out.push_back('>');
    } else if (entity == "quot") {
      out.push_back('"');
    } else if (entity == "apos") {
      out.push_back('\'');
    } else if (!entity.empty() && entity.front() == '#') {
      unsigned long code = 0;
      bool hex = entity.size() > 1 && (entity[1] == 'x' || entity[1] == 'X');
      bool ok = true;
      for (std::size_t k = hex ? 2U : 1U; k < entity.size(); ++k) {
        const int digit = hex ? hex_value(entity[k]) : (entity[k] >= '0' && entity[k] <= '9'
                                                           ? entity[k] - '0'
                                                           : -1);
        if (digit < 0) {
          ok = false;
          break;
        }
        code = code * (hex ? 16U : 10U) + static_cast<unsigned long>(digit);
        if (code > 0x10FFFFUL) {
          ok = false;
          break;
        }
      }
      if (ok && code > 0) {
        if (code < 0x80UL) {
          out.push_back(static_cast<char>(code));
        } else if (code < 0x800UL) {
          out.push_back(static_cast<char>(0xC0U | (code >> 6U)));
          out.push_back(static_cast<char>(0x80U | (code & 0x3FU)));
        } else if (code < 0x10000UL) {
          out.push_back(static_cast<char>(0xE0U | (code >> 12U)));
          out.push_back(static_cast<char>(0x80U | ((code >> 6U) & 0x3FU)));
          out.push_back(static_cast<char>(0x80U | (code & 0x3FU)));
        } else {
          out.push_back(static_cast<char>(0xF0U | (code >> 18U)));
          out.push_back(static_cast<char>(0x80U | ((code >> 12U) & 0x3FU)));
          out.push_back(static_cast<char>(0x80U | ((code >> 6U) & 0x3FU)));
          out.push_back(static_cast<char>(0x80U | (code & 0x3FU)));
        }
      } else {
        out.append(text.substr(i, semi - i + 1));
      }
    } else {
      out.append(text.substr(i, semi - i + 1));
    }
    i = semi + 1;
  }
  return out;
}

std::string xml_escape(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  for (const char ch : text) {
    switch (ch) {
      case '&':
        out += "&amp;";
        break;
      case '<':
        out += "&lt;";
        break;
      case '>':
        out += "&gt;";
        break;
      case '"':
        out += "&quot;";
        break;
      case '\'':
        out += "&apos;";
        break;
      default:
        out.push_back(ch);
        break;
    }
  }
  return out;
}

std::string percent_decode(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  for (std::size_t i = 0; i < text.size(); ++i) {
    if (text[i] == '%' && i + 2 < text.size()) {
      const int hi = hex_value(text[i + 1]);
      const int lo = hex_value(text[i + 2]);
      if (hi >= 0 && lo >= 0) {
        out.push_back(static_cast<char>((hi << 4) | lo));
        i += 2;
        continue;
      }
    }
    out.push_back(text[i]);
  }
  return out;
}

struct XmlTag {
  std::size_t start = 0;
  std::size_t end = 0;
  std::string_view name;
  std::string_view local;
  std::string_view attrs;
  bool closing = false;
  bool self_closing = false;
};

bool next_tag(std::string_view xml, std::size_t from, XmlTag& tag) {
  std::size_t pos = from;
  while (pos < xml.size()) {
    const std::size_t lt = xml.find('<', pos);
    if (lt == std::string_view::npos) {
      return false;
    }
    if (starts_with(xml.substr(lt), "<!--")) {
      const std::size_t end = xml.find("-->", lt + 4);
      pos = end == std::string_view::npos ? xml.size() : end + 3;
      continue;
    }
    if (starts_with(xml.substr(lt), "<![CDATA[")) {
      const std::size_t end = xml.find("]]>", lt + 9);
      pos = end == std::string_view::npos ? xml.size() : end + 3;
      continue;
    }
    if (lt + 1 < xml.size() && (xml[lt + 1] == '?' || xml[lt + 1] == '!')) {
      const std::size_t end = xml.find('>', lt + 2);
      pos = end == std::string_view::npos ? xml.size() : end + 1;
      continue;
    }
    const std::size_t end = xml.find('>', lt + 1);
    if (end == std::string_view::npos) {
      return false;
    }
    tag = XmlTag{};
    tag.start = lt;
    tag.end = end + 1;
    std::size_t p = lt + 1;
    if (p < end && xml[p] == '/') {
      tag.closing = true;
      ++p;
    }
    const std::size_t name_start = p;
    while (p < end && !is_space(xml[p]) && xml[p] != '/' && xml[p] != '>') {
      ++p;
    }
    tag.name = xml.substr(name_start, p - name_start);
    const std::size_t colon = tag.name.find(':');
    tag.local = colon == std::string_view::npos ? tag.name : tag.name.substr(colon + 1);
    std::size_t attrs_start = p;
    std::size_t attrs_end = end;
    while (attrs_end > attrs_start && is_space(xml[attrs_end - 1])) {
      --attrs_end;
    }
    if (attrs_end > attrs_start && xml[attrs_end - 1] == '/') {
      tag.self_closing = true;
      --attrs_end;
    }
    if (attrs_start > attrs_end) {
      attrs_start = attrs_end;
    }
    tag.attrs = xml.substr(attrs_start, attrs_end - attrs_start);
    return true;
  }
  return false;
}

struct XmlElement {
  std::string_view attrs;
  std::string_view inner;
};

std::vector<XmlElement> find_elements(std::string_view xml, std::string_view local_name) {
  std::vector<XmlElement> out;
  std::size_t pos = 0;
  XmlTag tag;
  while (next_tag(xml, pos, tag)) {
    if (tag.closing || tag.local != local_name) {
      pos = tag.end;
      continue;
    }
    if (tag.self_closing) {
      out.push_back(XmlElement{tag.attrs, {}});
      pos = tag.end;
      continue;
    }
    int depth = 1;
    std::size_t inner_end = xml.size();
    std::size_t after_close = xml.size();
    std::size_t search = tag.end;
    XmlTag nested;
    while (next_tag(xml, search, nested)) {
      if (nested.local == local_name) {
        if (nested.closing) {
          --depth;
          if (depth == 0) {
            inner_end = nested.start;
            after_close = nested.end;
            break;
          }
        } else if (!nested.self_closing) {
          ++depth;
        }
      }
      search = nested.end;
      if (search >= xml.size()) {
        break;
      }
    }
    out.push_back(XmlElement{tag.attrs, xml.substr(tag.end, inner_end - tag.end)});
    pos = after_close;
  }
  return out;
}

std::string find_text(std::string_view xml, std::string_view local_name) {
  const auto elements = find_elements(xml, local_name);
  for (const XmlElement& element : elements) {
    std::string_view inner = element.inner;
    const std::string_view cdata_prefix = "<![CDATA[";
    if (starts_with(inner, cdata_prefix)) {
      const std::size_t end = inner.find("]]>");
      if (end != std::string_view::npos) {
        return std::string(inner.substr(cdata_prefix.size(), end - cdata_prefix.size()));
      }
    }
    const std::string text = trim_copy(xml_unescape(inner));
    if (!text.empty()) {
      return text;
    }
  }
  return {};
}

std::string attribute_value(std::string_view attrs, std::string_view name) {
  std::size_t pos = 0;
  while (pos < attrs.size()) {
    while (pos < attrs.size() && is_space(attrs[pos])) {
      ++pos;
    }
    const std::size_t key_start = pos;
    while (pos < attrs.size() && !is_space(attrs[pos]) && attrs[pos] != '=') {
      ++pos;
    }
    const std::string_view key = attrs.substr(key_start, pos - key_start);
    while (pos < attrs.size() && is_space(attrs[pos])) {
      ++pos;
    }
    if (pos >= attrs.size() || attrs[pos] != '=') {
      ++pos;
      continue;
    }
    ++pos;
    while (pos < attrs.size() && is_space(attrs[pos])) {
      ++pos;
    }
    if (pos >= attrs.size() || (attrs[pos] != '"' && attrs[pos] != '\'')) {
      continue;
    }
    const char quote = attrs[pos++];
    const std::size_t value_start = pos;
    while (pos < attrs.size() && attrs[pos] != quote) {
      ++pos;
    }
    const std::string_view value = attrs.substr(value_start, pos - value_start);
    if (pos < attrs.size()) {
      ++pos;
    }
    if (key == name) {
      return xml_unescape(value);
    }
  }
  return {};
}

// --- SHA-1 + Base64 for WS-Security PasswordDigest --------------------------

std::uint32_t rotate_left(std::uint32_t value, int bits) {
  return (value << bits) | (value >> (32 - bits));
}

std::array<std::uint8_t, 20> sha1_digest(std::string_view data) {
  std::uint32_t h[5] = {0x67452301U, 0xEFCDAB89U, 0x98BADCFEU, 0x10325476U, 0xC3D2E1F0U};
  const std::uint64_t bit_length = static_cast<std::uint64_t>(data.size()) * 8ULL;
  std::string message(data);
  message.push_back(static_cast<char>(0x80));
  while ((message.size() % 64U) != 56U) {
    message.push_back('\0');
  }
  for (int shift = 56; shift >= 0; shift -= 8) {
    message.push_back(static_cast<char>((bit_length >> static_cast<unsigned>(shift)) & 0xFFU));
  }
  for (std::size_t chunk = 0; chunk < message.size(); chunk += 64U) {
    std::uint32_t w[80] = {};
    for (std::size_t i = 0; i < 16U; ++i) {
      const auto* bytes = reinterpret_cast<const unsigned char*>(message.data() + chunk + i * 4U);
      w[i] = (static_cast<std::uint32_t>(bytes[0]) << 24U) |
             (static_cast<std::uint32_t>(bytes[1]) << 16U) |
             (static_cast<std::uint32_t>(bytes[2]) << 8U) | static_cast<std::uint32_t>(bytes[3]);
    }
    for (std::size_t i = 16U; i < 80U; ++i) {
      w[i] = rotate_left(w[i - 3U] ^ w[i - 8U] ^ w[i - 14U] ^ w[i - 16U], 1);
    }
    std::uint32_t a = h[0];
    std::uint32_t b = h[1];
    std::uint32_t c = h[2];
    std::uint32_t d = h[3];
    std::uint32_t e = h[4];
    for (std::size_t i = 0; i < 80U; ++i) {
      std::uint32_t f = 0;
      std::uint32_t k = 0;
      if (i < 20U) {
        f = (b & c) | ((~b) & d);
        k = 0x5A827999U;
      } else if (i < 40U) {
        f = b ^ c ^ d;
        k = 0x6ED9EBA1U;
      } else if (i < 60U) {
        f = (b & c) | (b & d) | (c & d);
        k = 0x8F1BBCDCU;
      } else {
        f = b ^ c ^ d;
        k = 0xCA62C1D6U;
      }
      const std::uint32_t temp = rotate_left(a, 5) + f + e + k + w[i];
      e = d;
      d = c;
      c = rotate_left(b, 30);
      b = a;
      a = temp;
    }
    h[0] += a;
    h[1] += b;
    h[2] += c;
    h[3] += d;
    h[4] += e;
  }
  std::array<std::uint8_t, 20> digest{};
  for (std::size_t i = 0; i < 5U; ++i) {
    digest[i * 4U] = static_cast<std::uint8_t>((h[i] >> 24U) & 0xFFU);
    digest[i * 4U + 1U] = static_cast<std::uint8_t>((h[i] >> 16U) & 0xFFU);
    digest[i * 4U + 2U] = static_cast<std::uint8_t>((h[i] >> 8U) & 0xFFU);
    digest[i * 4U + 3U] = static_cast<std::uint8_t>(h[i] & 0xFFU);
  }
  return digest;
}

std::string strip_uri_credentials(std::string_view uri) {
  const std::size_t scheme_end = uri.find("://");
  if (scheme_end == std::string_view::npos) {
    return std::string(uri);
  }
  const std::size_t authority_start = scheme_end + 3;
  std::size_t authority_end = uri.find_first_of("/?#", authority_start);
  if (authority_end == std::string_view::npos) {
    authority_end = uri.size();
  }
  const std::size_t at = uri.rfind('@', authority_end);
  if (at == std::string_view::npos || at < authority_start || at >= authority_end) {
    return std::string(uri);
  }
  std::string out(uri.substr(0, authority_start));
  out.append(uri.substr(at + 1));
  return out;
}

std::string parse_soap_fault(std::string_view xml) {
  const auto faults = find_elements(xml, "Fault");
  if (faults.empty()) {
    return {};
  }
  const std::string_view fault = faults.front().inner;
  std::string reason = find_text(fault, "Text");
  if (reason.empty()) {
    reason = find_text(fault, "faultstring");
  }
  if (reason.empty()) {
    reason = find_text(xml, "faultstring");
  }
  if (reason.empty()) {
    reason = "SOAP Fault";
  }
  return reason;
}

std::string normalize_device_url(std::string url) {
  url = trim_copy(url);
  if (url.empty()) {
    return {};
  }
  if (url.find("://") == std::string::npos) {
    url = "http://" + url;
  }
  if (!starts_with(url, "http://") && !starts_with(url, "https://")) {
    return {};
  }
  const std::size_t scheme_end = url.find("://") + 3;
  const std::size_t slash = url.find('/', scheme_end);
  if (slash == std::string::npos) {
    url += "/onvif/device_service";
  } else if (slash + 1 == url.size()) {
    url += "onvif/device_service";
  }
  return url;
}

OnvifHttpResult default_http_post(const std::string& url, const std::string& soap_action,
                                  const std::string& body, int timeout_ms) {
  OnvifHttpResult result;
  auto client = alert::create_http_client();
  if (!client) {
    result.error = "HTTP client is not available";
    return result;
  }
  alert::HttpRequest request;
  request.method = "POST";
  request.url = url;
  request.timeout_ms = timeout_ms;
  request.headers.emplace_back("Content-Type", "application/soap+xml; charset=utf-8");
  request.headers.emplace_back("SOAPAction", "\"" + soap_action + "\"");
  request.body = body;
  const alert::HttpResponse response = client->send(request);
  result.transport_ok = response.transport_ok;
  result.status = response.status;
  result.body = response.body;
  result.error = response.error;
  return result;
}

std::string soap_envelope(std::string_view body, std::string_view username,
                          std::string_view password, std::int64_t now_utc_ms) {
  std::string header;
  if (!username.empty() || !password.empty()) {
    std::array<std::uint8_t, 16> nonce{};
    const auto random = core::crypto::random_bytes(nonce.size());
    if (random) {
      std::copy(random.value().begin(), random.value().end(), nonce.begin());
    } else {
      for (std::size_t i = 0; i < nonce.size(); ++i) {
        nonce[i] = static_cast<std::uint8_t>((static_cast<std::uint64_t>(now_utc_ms) >> ((i % 8U) * 8U)) ^
                                             (i * 37U));
      }
    }
    header = build_wsse_header(username, password, nonce, core::format_utc_ms(now_utc_ms));
  }
  std::string envelope =
      "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
      "<s:Envelope xmlns:s=\"http://www.w3.org/2003/05/soap-envelope\" "
      "xmlns:tds=\"http://www.onvif.org/ver10/device/wsdl\" "
      "xmlns:trt=\"http://www.onvif.org/ver10/media/wsdl\" "
      "xmlns:tt=\"http://www.onvif.org/ver10/schema\">"
      "<s:Header>";
  envelope += header;
  envelope += "</s:Header><s:Body>";
  envelope.append(body);
  envelope += "</s:Body></s:Envelope>";
  return envelope;
}

std::string parse_profile_stream_uri(std::string_view response) {
  return strip_uri_credentials(find_text(response, "Uri"));
}

std::string parse_media_xaddr(std::string_view capabilities) {
  const auto media = find_elements(capabilities, "Media");
  for (const XmlElement& element : media) {
    std::string xaddr = find_text(element.inner, "XAddr");
    if (starts_with(xaddr, "http://") || starts_with(xaddr, "https://")) {
      return xaddr;
    }
  }
  const std::string fallback = find_text(capabilities, "XAddr");
  if (starts_with(fallback, "http://") || starts_with(fallback, "https://")) {
    return fallback;
  }
  return {};
}

// --- WS-Discovery socket handling -------------------------------------------

#ifdef _WIN32
struct WinsockGuard {
  WinsockGuard() {
    WSADATA data{};
    WSAStartup(MAKEWORD(2, 2), &data);
  }
};
struct UdpSocket {
  SOCKET handle = INVALID_SOCKET;
  ~UdpSocket() {
    if (handle != INVALID_SOCKET) {
      closesocket(handle);
    }
  }
};
constexpr int kSocketError = SOCKET_ERROR;
#else
struct UdpSocket {
  int handle = -1;
  ~UdpSocket() {
    if (handle >= 0) {
      ::close(handle);
    }
  }
};
constexpr int kSocketError = -1;
#endif

}  // namespace

std::string base64_encode(std::string_view bytes) {
  static constexpr char kTable[] =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string out;
  out.reserve(((bytes.size() + 2U) / 3U) * 4U);
  std::size_t i = 0;
  while (i + 3U <= bytes.size()) {
    const auto a = static_cast<unsigned char>(bytes[i]);
    const auto b = static_cast<unsigned char>(bytes[i + 1U]);
    const auto c = static_cast<unsigned char>(bytes[i + 2U]);
    out.push_back(kTable[(a >> 2U) & 0x3FU]);
    out.push_back(kTable[((a & 0x03U) << 4U) | ((b >> 4U) & 0x0FU)]);
    out.push_back(kTable[((b & 0x0FU) << 2U) | ((c >> 6U) & 0x03U)]);
    out.push_back(kTable[c & 0x3FU]);
    i += 3U;
  }
  if (i + 1U == bytes.size()) {
    const auto a = static_cast<unsigned char>(bytes[i]);
    out.push_back(kTable[(a >> 2U) & 0x3FU]);
    out.push_back(kTable[(a & 0x03U) << 4U]);
    out += "==";
  } else if (i + 2U == bytes.size()) {
    const auto a = static_cast<unsigned char>(bytes[i]);
    const auto b = static_cast<unsigned char>(bytes[i + 1U]);
    out.push_back(kTable[(a >> 2U) & 0x3FU]);
    out.push_back(kTable[((a & 0x03U) << 4U) | ((b >> 4U) & 0x0FU)]);
    out.push_back(kTable[(b & 0x0FU) << 2U]);
    out.push_back('=');
  }
  return out;
}

std::string sha1_hex(std::string_view bytes) {
  static constexpr char kHex[] = "0123456789abcdef";
  const auto digest = sha1_digest(bytes);
  std::string out;
  out.reserve(40U);
  for (const std::uint8_t byte : digest) {
    out.push_back(kHex[(byte >> 4U) & 0x0FU]);
    out.push_back(kHex[byte & 0x0FU]);
  }
  return out;
}

std::string build_wsse_header(std::string_view username, std::string_view password,
                              std::span<const std::uint8_t> nonce,
                              std::string_view created_utc) {
  std::string digest_input;
  digest_input.reserve(nonce.size() + created_utc.size() + password.size());
  digest_input.append(reinterpret_cast<const char*>(nonce.data()), nonce.size());
  digest_input.append(created_utc);
  digest_input.append(password);
  const auto digest = sha1_digest(digest_input);
  const std::string digest_text(reinterpret_cast<const char*>(digest.data()), digest.size());
  const std::string nonce_text(reinterpret_cast<const char*>(nonce.data()), nonce.size());
  return "<wsse:Security s:mustUnderstand=\"1\" "
         "xmlns:wsse=\"http://docs.oasis-open.org/wss/2004/01/oasis-200401-wss-wssecurity-secext-1.0.xsd\" "
         "xmlns:wsu=\"http://docs.oasis-open.org/wss/2004/01/oasis-200401-wss-wssecurity-utility-1.0.xsd\">"
         "<wsse:UsernameToken>"
         "<wsse:Username>" + xml_escape(username) + "</wsse:Username>"
         "<wsse:Password Type=\"http://docs.oasis-open.org/wss/2004/01/oasis-200401-wss-username-token-profile-1.0#PasswordDigest\">" +
         base64_encode(digest_text) +
         "</wsse:Password>"
         "<wsse:Nonce EncodingType=\"http://docs.oasis-open.org/wss/2004/01/oasis-200401-wss-soap-message-security-1.0#Base64Binary\">" +
         base64_encode(nonce_text) +
         "</wsse:Nonce>"
         "<wsu:Created>" + xml_escape(created_utc) + "</wsu:Created>"
         "</wsse:UsernameToken></wsse:Security>";
}

std::string build_probe_message(std::string_view message_id) {
  return "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
         "<e:Envelope xmlns:e=\"http://www.w3.org/2003/05/soap-envelope\" "
         "xmlns:w=\"http://schemas.xmlsoap.org/ws/2004/08/addressing\" "
         "xmlns:d=\"http://schemas.xmlsoap.org/ws/2005/04/discovery\" "
         "xmlns:dn=\"http://www.onvif.org/ver10/network/wsdl\">"
         "<e:Header>"
         "<w:MessageID>" + xml_escape(message_id) + "</w:MessageID>"
         "<w:To e:mustUnderstand=\"true\">urn:schemas-xmlsoap-org:ws:2005:04:discovery</w:To>"
         "<w:Action e:mustUnderstand=\"true\">http://schemas.xmlsoap.org/ws/2005/04/discovery/Probe</w:Action>"
         "</e:Header>"
         "<e:Body><d:Probe><d:Types>dn:NetworkVideoTransmitter</d:Types></d:Probe></e:Body>"
         "</e:Envelope>";
}

std::vector<DiscoveredDevice> parse_discovery_response(std::string_view xml) {
  std::vector<DiscoveredDevice> devices;
  for (const XmlElement& match : find_elements(xml, "ProbeMatch")) {
    DiscoveredDevice device;
    device.endpoint_reference = find_text(match.inner, "Address");
    device.types = find_text(match.inner, "Types");
    const std::string xaddrs_text = find_text(match.inner, "XAddrs");
    device.xaddrs = split_whitespace(xaddrs_text);
    for (const std::string& xaddr : device.xaddrs) {
      if (starts_with(xaddr, "http://") || starts_with(xaddr, "https://")) {
        device.xaddr = xaddr;
        break;
      }
    }
    if (device.xaddr.empty()) {
      continue;  // no HTTP device service endpoint to probe
    }
    const std::string scopes_text = find_text(match.inner, "Scopes");
    device.scopes = split_whitespace(scopes_text);
    for (const std::string& scope : device.scopes) {
      const std::string_view value(scope);
      const std::string_view name_prefix = "onvif://www.onvif.org/name/";
      const std::string_view location_prefix = "onvif://www.onvif.org/location/";
      if (starts_with(value, name_prefix)) {
        device.name = percent_decode(value.substr(name_prefix.size()));
      } else if (starts_with(value, location_prefix)) {
        device.location = percent_decode(value.substr(location_prefix.size()));
      }
    }
    if (device.name.empty()) {
      device.name = "ONVIF camera";
    }
    devices.push_back(std::move(device));
  }
  return devices;
}

core::Result<std::vector<DiscoveredDevice>> discover(const OnvifDiscoveryOptions& options) {
#ifdef _WIN32
  static WinsockGuard winsock;
  (void)winsock;
#endif
  const int timeout_ms = std::clamp(options.timeout_ms, 50, 5000);
  const int max_devices = std::clamp(options.max_devices, 1, 128);
  UdpSocket socket_holder;
#ifdef _WIN32
  socket_holder.handle = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  if (socket_holder.handle == INVALID_SOCKET) {
    return Error{ErrorCode::io_error, "cannot create UDP discovery socket", "onvif_discovery"};
  }
#else
  socket_holder.handle = ::socket(AF_INET, SOCK_DGRAM, 0);
  if (socket_holder.handle < 0) {
    return Error{ErrorCode::io_error,
                 "cannot create UDP discovery socket: " + std::string(std::strerror(errno)),
                 "onvif_discovery"};
  }
#endif
  sockaddr_in local{};
  local.sin_family = AF_INET;
  local.sin_addr.s_addr = htonl(INADDR_ANY);
  local.sin_port = 0;
  if (::bind(socket_holder.handle, reinterpret_cast<sockaddr*>(&local),
             static_cast<SocketLength>(sizeof(local))) != 0) {
    return Error{ErrorCode::io_error, "cannot bind UDP discovery socket", "onvif_discovery"};
  }
  sockaddr_in target{};
  target.sin_family = AF_INET;
  target.sin_port = htons(static_cast<unsigned short>(std::clamp(options.target_port, 1, 65535)));
  if (::inet_pton(AF_INET, options.target_address.c_str(), &target.sin_addr) != 1) {
    return Error{ErrorCode::invalid_argument,
                 "invalid IPv4 discovery target address '" + options.target_address + "'",
                 "onvif_discovery"};
  }
  const auto random = core::crypto::random_hex(16);
  const std::string message_id =
      "uuid:" + (random ? random.value() : std::to_string(core::utc_now_ms()));
  const std::string probe = build_probe_message(message_id);
  const int sent = static_cast<int>(::sendto(
      socket_holder.handle, probe.data(), static_cast<int>(probe.size()), 0,
      reinterpret_cast<sockaddr*>(&target), static_cast<SocketLength>(sizeof(target))));
  if (sent < 0) {
    return Error{ErrorCode::io_error, "cannot send WS-Discovery probe", "onvif_discovery"};
  }

  std::vector<DiscoveredDevice> devices;
  std::set<std::string> seen;
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  while (static_cast<int>(devices.size()) < max_devices) {
    const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
                               deadline - std::chrono::steady_clock::now())
                               .count();
    if (remaining <= 0) {
      break;
    }
    fd_set readfds;
    FD_ZERO(&readfds);
    FD_SET(socket_holder.handle, &readfds);
    timeval timeout{};
    timeout.tv_sec = static_cast<long>(remaining / 1000);
    timeout.tv_usec = static_cast<long>((remaining % 1000) * 1000);
#ifdef _WIN32
    const int ready = ::select(0, &readfds, nullptr, nullptr, &timeout);
#else
    const int ready =
        ::select(socket_holder.handle + 1, &readfds, nullptr, nullptr, &timeout);
#endif
    if (ready < 0) {
      break;
    }
    if (ready == 0) {
      break;
    }
    char buffer[65536];
    sockaddr_in from{};
    SocketLength from_length = static_cast<SocketLength>(sizeof(from));
    const int received = static_cast<int>(
        ::recvfrom(socket_holder.handle, buffer, static_cast<int>(sizeof(buffer)), 0,
                   reinterpret_cast<sockaddr*>(&from), &from_length));
    if (received <= 0) {
      continue;
    }
    for (DiscoveredDevice& device :
         parse_discovery_response(std::string_view(buffer, static_cast<std::size_t>(received)))) {
      const std::string key = device.xaddr + "|" + device.endpoint_reference;
      if (seen.insert(key).second) {
        devices.push_back(std::move(device));
      }
    }
  }
  return devices;
}

core::Result<OnvifProbeResult> probe_device(const std::string& device_url,
                                            const std::string& username,
                                            const std::string& password,
                                            const std::string& profile_token,
                                            int timeout_ms,
                                            const OnvifHttpPost& http_post) {
  const std::string raw_url = trim_copy(device_url);
  if (raw_url.find_first_of(" \t\r\n") != std::string::npos) {
    return Error{ErrorCode::invalid_argument, "invalid ONVIF device URL", "onvif"};
  }
  const std::string normalized = normalize_device_url(raw_url);
  if (normalized.empty()) {
    return Error{ErrorCode::invalid_argument,
                 "ONVIF device URL must start with http:// or https://", "onvif"};
  }
  const std::size_t scheme_end = normalized.find("://") + 3;
  const std::size_t authority_end = normalized.find_first_of("/?#", scheme_end);
  if (normalized.rfind('@', authority_end) != std::string::npos &&
      normalized.rfind('@', authority_end) >= scheme_end &&
      normalized.rfind('@', authority_end) < authority_end) {
    return Error{ErrorCode::invalid_argument,
                 "ONVIF device URL must not embed credentials; use the username/password fields",
                 "onvif"};
  }
  const int bounded_timeout = std::clamp(timeout_ms, 200, 60'000);
  const OnvifHttpPost post = http_post ? http_post : OnvifHttpPost{default_http_post};

  const auto call = [&](const std::string& service_url, const std::string& soap_action,
                        const std::string& body) -> core::Result<std::string> {
    const std::string envelope =
        soap_envelope(body, username, password, core::utc_now_ms());
    const OnvifHttpResult response = post(service_url, soap_action, envelope, bounded_timeout);
    if (!response.transport_ok) {
      return Error{ErrorCode::io_error,
                   "cannot reach ONVIF device: " +
                       core::redact::text(response.error.empty() ? "transport error"
                                                                 : response.error),
                   "onvif"};
    }
    const std::string fault = parse_soap_fault(response.body);
    if (response.status < 200 || response.status >= 300) {
      if (response.status == 401 || response.status == 403) {
        return Error{ErrorCode::unauthorized,
                     "ONVIF authentication failed (HTTP " + std::to_string(response.status) + ")",
                     "onvif"};
      }
      return Error{ErrorCode::io_error,
                   "ONVIF service returned HTTP " + std::to_string(response.status) +
                       (fault.empty() ? std::string{} : ": " + core::redact::text(fault)),
                   "onvif"};
    }
    if (!fault.empty()) {
      return Error{ErrorCode::io_error, "ONVIF error: " + core::redact::text(fault), "onvif"};
    }
    return response.body;
  };

  const std::string device_action_base = "http://www.onvif.org/ver10/device/wsdl/";
  const std::string media_action_base = "http://www.onvif.org/ver10/media/wsdl/";
  const auto capabilities = call(
      normalized, device_action_base + "GetCapabilities",
      "<tds:GetCapabilities><tds:Category>All</tds:Category></tds:GetCapabilities>");
  if (!capabilities) {
    return capabilities.error();
  }
  OnvifProbeResult result;
  result.device_url = normalized;
  result.media_service_url = parse_media_xaddr(capabilities.value());
  if (result.media_service_url.empty()) {
    if (normalized.size() >= 17U &&
        normalized.compare(normalized.size() - 17U, 17U, "/onvif/device_service") == 0) {
      result.media_service_url =
          normalized.substr(0, normalized.size() - std::string_view("/device_service").size()) +
          "/Media";
    } else {
      result.media_service_url = normalized;
    }
  }
  const auto info = call(normalized, device_action_base + "GetDeviceInformation",
                         "<tds:GetDeviceInformation/>");
  if (info) {
    result.info.manufacturer = find_text(info.value(), "Manufacturer");
    result.info.model = find_text(info.value(), "Model");
    result.info.firmware_version = find_text(info.value(), "FirmwareVersion");
    result.info.serial_number = find_text(info.value(), "SerialNumber");
    result.info.hardware_id = find_text(info.value(), "HardwareId");
  } else if (info.error().code == ErrorCode::unauthorized) {
    return info.error();
  }

  auto profiles = call(result.media_service_url, media_action_base + "GetProfiles",
                       "<trt:GetProfiles/>");
  if (!profiles && result.media_service_url != normalized) {
    profiles = call(normalized, media_action_base + "GetProfiles", "<trt:GetProfiles/>");
    if (profiles) {
      result.media_service_url = normalized;
    }
  }
  if (!profiles) {
    return profiles.error();
  }
  std::vector<OnvifProfile> parsed_profiles;
  for (const XmlElement& profile : find_elements(profiles.value(), "Profiles")) {
    OnvifProfile parsed;
    parsed.token = attribute_value(profile.attrs, "token");
    if (parsed.token.empty()) {
      continue;
    }
    parsed.name = find_text(profile.inner, "Name");
    parsed.width = std::atoi(find_text(profile.inner, "Width").c_str());
    parsed.height = std::atoi(find_text(profile.inner, "Height").c_str());
    const std::string fps_text = find_text(profile.inner, "FrameRateLimit");
    parsed.fps = fps_text.empty() ? 0.0 : std::atof(fps_text.c_str());
    parsed_profiles.push_back(std::move(parsed));
  }
  if (parsed_profiles.empty()) {
    return Error{ErrorCode::parse_error, "ONVIF device returned no media profiles", "onvif"};
  }
  if (!profile_token.empty()) {
    const auto found = std::find_if(parsed_profiles.begin(), parsed_profiles.end(),
                                    [&](const OnvifProfile& profile) {
                                      return profile.token == profile_token;
                                    });
    if (found == parsed_profiles.end()) {
      return Error{ErrorCode::not_found,
                   "ONVIF profile '" + profile_token + "' was not found", "onvif"};
    }
    OnvifProfile selected = *found;
    parsed_profiles.clear();
    parsed_profiles.push_back(std::move(selected));
  }
  if (parsed_profiles.size() > 4U) {
    parsed_profiles.resize(4U);
  }
  std::string last_uri_error;
  for (OnvifProfile& profile : parsed_profiles) {
    const std::string body =
        "<trt:GetStreamUri><trt:StreamSetup><tt:Stream>RTP-Unicast</tt:Stream>"
        "<tt:Transport><tt:Protocol>RTSP</tt:Protocol></tt:Transport></trt:StreamSetup>"
        "<trt:ProfileToken>" + xml_escape(profile.token) + "</trt:ProfileToken></trt:GetStreamUri>";
    const auto stream = call(result.media_service_url, media_action_base + "GetStreamUri", body);
    if (stream) {
      profile.stream_uri = parse_profile_stream_uri(stream.value());
    } else {
      last_uri_error = stream.error().message;
    }
  }
  const bool has_uri = std::any_of(parsed_profiles.begin(), parsed_profiles.end(),
                                   [](const OnvifProfile& profile) {
                                     return !profile.stream_uri.empty();
                                   });
  if (!has_uri) {
    return Error{ErrorCode::io_error,
                 "ONVIF device did not return a stream URI" +
                     (last_uri_error.empty() ? std::string{} : ": " + last_uri_error),
                 "onvif"};
  }
  result.profiles = std::move(parsed_profiles);
  return result;
}

}  // namespace sentinel::onvif
