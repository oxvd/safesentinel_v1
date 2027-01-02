#include "api/routes.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "alert/alert_dispatcher.hpp"
#include "alert/alert_payload.hpp"
#include "api/auth_service.hpp"
#include "api/camera_capture.hpp"
#include "api/config_service.hpp"
#include "api/guard_presenter.hpp"
#include "api/preview_hub.hpp"
#include "api/zip_archive.hpp"
#include "baseline/baseline_service.hpp"
#include "core/atomic_file.hpp"
#include "core/config.hpp"
#include "core/crypto.hpp"
#include "core/logging.hpp"
#include "core/metrics.hpp"
#include "core/redact.hpp"
#include "core/result.hpp"
#include "core/system_stats.hpp"
#include "core/time.hpp"
#include "core/version.hpp"
#include "evidence/evidence_service.hpp"
#include "onvif/onvif.hpp"
#include "store/alert_repo.hpp"
#include "store/config_repo.hpp"
#include "store/event_repo.hpp"
#include "store/health_repo.hpp"
#include "store/sqlite.hpp"
#include "store/system_event_repo.hpp"
#include "verify/verification_service.hpp"

namespace sentinel::api {
namespace {

using core::ErrorCode;
using nlohmann::json;

constexpr const char* kJsonContentType = "application/json; charset=utf-8";
constexpr const char* kSessionCookie = "safe_sentinel_session";
constexpr const char* kCsrfCookie = "safe_sentinel_csrf";
constexpr std::size_t kBackupRetentionCount = 20;

std::string trim_copy_text(std::string_view text) {
  while (!text.empty() && (text.front() == ' ' || text.front() == '\t' ||
                           text.front() == '\r' || text.front() == '\n')) {
    text.remove_prefix(1);
  }
  while (!text.empty() && (text.back() == ' ' || text.back() == '\t' ||
                           text.back() == '\r' || text.back() == '\n')) {
    text.remove_suffix(1);
  }
  return std::string(text);
}

void prune_backup_archives(const std::filesystem::path& backup_dir, std::size_t keep) {
  if (keep == 0) {
    return;
  }
  std::error_code ec;
  std::vector<std::filesystem::path> archives;
  std::filesystem::directory_iterator it(backup_dir, ec);
  const std::filesystem::directory_iterator end;
  while (!ec && it != end) {
    const std::filesystem::path path = it->path();
    std::error_code entry_ec;
    if (it->is_regular_file(entry_ec) && !entry_ec && path.extension() == ".zip" &&
        path.filename().string().rfind("sentinel-", 0) == 0) {
      archives.push_back(path);
    }
    it.increment(ec);
  }
  if (archives.size() <= keep) {
    return;
  }
  std::sort(archives.begin(), archives.end());
  const std::size_t remove_count = archives.size() - keep;
  for (std::size_t i = 0; i < remove_count; ++i) {
    std::error_code remove_ec;
    std::filesystem::remove(archives[i], remove_ec);
  }
}

// ---------------------------------------------------------------------------
// Response helpers
// ---------------------------------------------------------------------------

void set_json(httplib::Response& res, int status, const json& body) {
  res.status = status;
  res.set_content(body.dump(), kJsonContentType);
}

void set_error(httplib::Response& res, int status, std::string_view code,
               std::string_view message, json details = nullptr) {
  json error{{"code", std::string(code)}, {"message", std::string(message)}};
  if (!details.is_null()) {
    error["details"] = std::move(details);
  }
  set_json(res, status, json{{"ok", false}, {"error", std::move(error)}});
}

int status_for(ErrorCode code) {
  switch (code) {
    case ErrorCode::unauthorized:
      return 401;
    case ErrorCode::forbidden:
      return 403;
    case ErrorCode::not_found:
      return 404;
    case ErrorCode::conflict:
      return 409;
    case ErrorCode::validation_error:
      return 422;
    case ErrorCode::invalid_argument:
      return 400;
    case ErrorCode::parse_error:
      return 400;
    case ErrorCode::rate_limited:
      return 429;
    case ErrorCode::not_implemented:
      return 501;
    case ErrorCode::timeout:
      return 504;
    default:
      return 500;
  }
}

void set_status_error(httplib::Response& res, const core::Error& error) {
  set_error(res, status_for(error.code), core::to_string(error.code), error.message);
}

// ---------------------------------------------------------------------------
// Request helpers
// ---------------------------------------------------------------------------

std::string client_ip(const httplib::Request& req) {
  return req.remote_addr.empty() ? std::string{} : req.remote_addr;
}

std::string query_param(const httplib::Request& req, const char* name) {
  return req.has_param(name) ? req.get_param_value(name) : std::string{};
}

std::string first_param(const httplib::Request& req, const char* first, const char* second) {
  std::string value = query_param(req, first);
  if (value.empty()) {
    value = query_param(req, second);
  }
  return value;
}

bool parse_int64_text(std::string_view text, std::int64_t& out) {
  if (text.empty()) {
    return false;
  }
  std::int64_t value = 0;
  const auto parsed = std::from_chars(text.data(), text.data() + text.size(), value);
  if (parsed.ec != std::errc{} || parsed.ptr != text.data() + text.size()) {
    return false;
  }
  out = value;
  return true;
}

std::optional<std::size_t> size_param(const httplib::Request& req, const char* name,
                                      std::size_t fallback, std::size_t min_value,
                                      std::size_t max_value, httplib::Response& res) {
  const std::string text = query_param(req, name);
  if (text.empty()) {
    return fallback;
  }
  std::int64_t value = 0;
  if (!parse_int64_text(text, value)) {
    set_error(res, 400, "invalid_argument", std::string("query parameter '") + name +
                                                 "' must be an integer");
    return std::nullopt;
  }
  if (value < 0) {
    set_error(res, 400, "invalid_argument", std::string("query parameter '") + name +
                                                 "' must be non-negative");
    return std::nullopt;
  }
  const std::size_t clamped = std::clamp<std::size_t>(static_cast<std::size_t>(value), min_value,
                                                      max_value);
  return clamped;
}

std::string cookie_value(const httplib::Request& req, std::string_view name) {
  if (!req.has_header("Cookie")) {
    return {};
  }
  const std::string header = req.get_header_value("Cookie");
  std::size_t pos = 0;
  while (pos < header.size()) {
    std::size_t end = header.find(';', pos);
    if (end == std::string::npos) {
      end = header.size();
    }
    std::string_view part(header.data() + pos, end - pos);
    while (!part.empty() && (part.front() == ' ' || part.front() == '\t')) {
      part.remove_prefix(1);
    }
    const std::size_t equals = part.find('=');
    if (equals != std::string_view::npos && part.substr(0, equals) == name) {
      return std::string(part.substr(equals + 1));
    }
    pos = end + 1;
  }
  return {};
}

void append_cookie(httplib::Response& res, const ApiContext& ctx, std::string_view name,
                   std::string_view value, bool http_only) {
  std::string cookie(name);
  cookie += '=';
  cookie += value;
  cookie += "; Path=/; SameSite=Strict";
  if (http_only) {
    cookie += "; HttpOnly";
  }
  if (ctx.secure_cookies) {
    cookie += "; Secure";
  }
  res.set_header("Set-Cookie", cookie);
}

void set_session_cookies(httplib::Response& res, const ApiContext& ctx, std::string_view token,
                         std::string_view csrf) {
  append_cookie(res, ctx, kSessionCookie, token, /*http_only=*/true);
  append_cookie(res, ctx, kCsrfCookie, csrf, /*http_only=*/true);
}

void clear_session_cookies(httplib::Response& res, const ApiContext& ctx) {
  const std::string secure = ctx.secure_cookies ? "; Secure" : "";
  res.set_header("Set-Cookie",
                 std::string(kSessionCookie) + "=; Path=/; SameSite=Strict; HttpOnly" + secure +
                     "; Max-Age=0");
  res.set_header("Set-Cookie", std::string(kCsrfCookie) +
                                   "=; Path=/; SameSite=Strict; HttpOnly" + secure +
                                   "; Max-Age=0");
}

bool is_json_content_type(const std::string& content_type) {
  std::string lower(content_type);
  std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char ch) {
    return static_cast<char>(std::tolower(ch));
  });
  return lower.rfind("application/json", 0) == 0;
}

bool parse_json_object(const httplib::Request& req, httplib::Response& res, json& out,
                       bool allow_empty = false) {
  if (req.body.empty()) {
    if (allow_empty) {
      out = json::object();
      return true;
    }
    set_error(res, 400, "invalid_argument", "request body is required");
    return false;
  }
  if (!is_json_content_type(req.get_header_value("Content-Type"))) {
    set_error(res, 415, "unsupported_media_type",
              "requests must use Content-Type: application/json");
    return false;
  }
  auto parsed = core::config::parse_json(req.body, "request body");
  if (!parsed) {
    const bool depth_or_size =
        parsed.error().message.find("nesting exceeds") != std::string::npos ||
        parsed.error().message.find("exceeds maximum size") != std::string::npos;
    set_error(res, 400, "invalid_argument",
              depth_or_size ? parsed.error().message : "request body is not valid JSON");
    return false;
  }
  out = std::move(parsed.value());
  if (!out.is_object()) {
    set_error(res, 400, "invalid_argument", "request body must be a JSON object");
    return false;
  }
  return true;
}

std::optional<AuthContext> require_auth(const httplib::Request& req, httplib::Response& res,
                                        ApiContext& ctx, Role minimum, bool check_csrf) {
  if (ctx.auth == nullptr) {
    set_error(res, 503, "service_unavailable", "authentication is not available");
    return std::nullopt;
  }
  const std::string token = cookie_value(req, kSessionCookie);
  if (token.empty()) {
    set_error(res, 401, "unauthorized", "authentication required");
    return std::nullopt;
  }
  const auto authenticated = ctx.auth->authenticate(token);
  if (!authenticated) {
    set_status_error(res, authenticated.error());
    return std::nullopt;
  }
  const AuthContext& context = authenticated.value();
  if (!context.has_role(minimum)) {
    set_error(res, 403, "forbidden", "your account is not allowed to perform this action");
    return std::nullopt;
  }
  const bool state_changing = req.method != "GET" && req.method != "HEAD" && req.method != "OPTIONS";
  if (check_csrf && state_changing) {
    const std::string header_token = req.get_header_value("X-CSRF-Token");
    const std::string csrf_cookie = cookie_value(req, kCsrfCookie);
    if (header_token.empty() || csrf_cookie.empty() || header_token != csrf_cookie ||
        !ctx.auth->validate_csrf(context, header_token)) {
      set_error(res, 403, "csrf_failed", "missing or invalid CSRF token");
      return std::nullopt;
    }
  }
  return context;
}

void audit_action(ApiContext& ctx, std::string_view actor, std::string_view action,
                  const json& detail, const httplib::Request& req) {
  if (ctx.auth != nullptr) {
    ctx.auth->record_audit(actor, action, detail.dump(), client_ip(req));
  }
}

std::int64_t now_ms(const ApiContext& ctx) {
  return ctx.now_utc_ms ? ctx.now_utc_ms() : core::utc_now_ms();
}

std::int64_t mono_now(const ApiContext& ctx) {
  return ctx.mono_now_ms ? ctx.mono_now_ms() : core::mono_now_ms();
}

std::string now_utc(const ApiContext& ctx) { return core::format_utc_ms(now_ms(ctx)); }

double uptime_seconds(const ApiContext& ctx) {
  const double elapsed =
      static_cast<double>(mono_now(ctx) - ctx.started_mono_ms) / 1000.0;
  return std::max(0.0, elapsed);
}

bool valid_id(std::string_view id) {
  if (id.empty() || id.size() > 128U) {
    return false;
  }
  for (const char ch : id) {
    const bool allowed = std::isalnum(static_cast<unsigned char>(ch)) != 0 || ch == '_' ||
                         ch == '-';
    if (!allowed) {
      return false;
    }
  }
  return true;
}

bool read_binary(const std::filesystem::path& path, std::string& out) {
  std::ifstream stream(path, std::ios::binary);
  if (!stream) {
    return false;
  }
  out.assign(std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>());
  return true;
}

std::string read_text_or_empty(const std::filesystem::path& path) {
  std::string out;
  (void)read_binary(path, out);
  return out;
}

// Reads at most the last `max_bytes` of a file. When starting mid-file, the
// leading partial line is dropped so callers never observe a torn JSON record.
std::string read_file_tail(const std::filesystem::path& path, std::size_t max_bytes) {
  if (max_bytes == 0) {
    return {};
  }
  std::ifstream stream(path, std::ios::binary | std::ios::ate);
  if (!stream) {
    return {};
  }
  const std::streamoff end = stream.tellg();
  if (end <= 0) {
    return {};
  }
  const std::uintmax_t size = static_cast<std::uintmax_t>(end);
  const std::uintmax_t start = size > max_bytes ? size - max_bytes : 0;
  stream.seekg(static_cast<std::streamoff>(start), std::ios::beg);
  if (!stream) {
    return {};
  }
  std::string out(static_cast<std::size_t>(size - start), '\0');
  if (!out.empty()) {
    stream.read(out.data(), static_cast<std::streamsize>(out.size()));
    out.resize(static_cast<std::size_t>(stream.gcount()));
  }
  if (start > 0) {
    const std::size_t newline = out.find('\n');
    if (newline == std::string::npos) {
      return {};
    }
    out.erase(0, newline + 1);
  }
  return out;
}

// Reads up to `max_bytes` from the start of a file and reports truncation.
std::string read_text_bounded(const std::filesystem::path& path, std::size_t max_bytes,
                              bool& truncated) {
  truncated = false;
  std::ifstream stream(path, std::ios::binary);
  if (!stream || max_bytes == 0) {
    return {};
  }
  std::string out(max_bytes, '\0');
  stream.read(out.data(), static_cast<std::streamsize>(out.size()));
  const std::streamsize got = stream.gcount();
  out.resize(got > 0 ? static_cast<std::size_t>(got) : 0U);
  truncated = stream.peek() != std::char_traits<char>::eof();
  return out;
}

const json* find_camera_json(const json& document, std::string_view camera_id) {
  const auto cameras = document.find("cameras");
  if (cameras == document.end() || !cameras->is_array()) {
    return nullptr;
  }
  for (const auto& camera : *cameras) {
    if (camera.is_object() && camera.value("id", std::string{}) == camera_id) {
      return &camera;
    }
  }
  return nullptr;
}

std::string site_name_of(const json& document) {
  const auto site = document.find("site");
  return site != document.end() && site->is_object() ? site->value("name", std::string{}) : "";
}

std::string site_timezone_of(const json& document) {
  const auto site = document.find("site");
  return site != document.end() && site->is_object() ? site->value("timezone", std::string("UTC"))
                                                     : "UTC";
}

std::string camera_name_of(const json& document, std::string_view camera_id) {
  const json* camera = find_camera_json(document, camera_id);
  return camera != nullptr ? camera->value("name", std::string(camera_id))
                           : std::string(camera_id);
}

std::string zone_name_of(const json& document, std::string_view camera_id,
                         std::string_view zone_id) {
  if (zone_id.empty()) {
    return {};
  }
  const json* camera = find_camera_json(document, camera_id);
  if (camera == nullptr) {
    return std::string(zone_id);
  }
  const auto zones = camera->find("zones");
  if (zones != camera->end() && zones->is_array()) {
    for (const auto& zone : *zones) {
      if (zone.is_object() && zone.value("id", std::string{}) == zone_id) {
        return zone.value("name", std::string(zone_id));
      }
    }
  }
  return std::string(zone_id);
}

json event_json(const ApiContext& ctx, const json& document, const store::EventRecord& event) {
  json payload =
      alert::build_event_payload(event, site_name_of(document), alert::AlertPurpose::alert);
  payload["camera_name"] = camera_name_of(document, event.camera_id);
  payload["zone_name"] =
      event.zone_id.has_value() ? zone_name_of(document, event.camera_id, *event.zone_id) : "";
  const bool has_snapshot = event.snapshot_path.has_value() && !event.snapshot_path->empty();
  const bool has_clip = event.clip_path.has_value() && !event.clip_path->empty();
  payload["has_snapshot"] = has_snapshot;
  payload["has_clip"] = has_clip;
  payload["snapshot_url"] =
      has_snapshot ? json("/api/events/" + event.id + "/snapshot") : json(nullptr);
  payload["clip_url"] = has_clip ? json("/api/events/" + event.id + "/clip") : json(nullptr);
  static_cast<void>(ctx);
  return payload;
}

json alert_json(const store::AlertRecord& alert) {
  json out;
  out["id"] = alert.id;
  out["event_id"] = alert.event_id;
  out["channel_id"] = alert.channel_id;
  out["purpose"] = alert.purpose;
  out["status"] = alert.status;
  out["attempts"] = alert.attempts;
  out["max_attempts"] = alert.max_attempts;
  out["next_attempt_at_utc"] =
      alert.next_attempt_at_utc.has_value() ? json(*alert.next_attempt_at_utc) : json(nullptr);
  out["last_error"] = alert.last_error.has_value() ? json(*alert.last_error) : json(nullptr);
  out["http_status"] = alert.http_status.has_value() ? json(*alert.http_status) : json(nullptr);
  out["created_at_utc"] = alert.created_at_utc;
  out["sent_at_utc"] = alert.sent_at_utc.has_value() ? json(*alert.sent_at_utc) : json(nullptr);
  out["updated_at_utc"] = alert.updated_at_utc;
  out["destination"] = alert.destination.has_value() ? json(*alert.destination) : json(nullptr);
  out["payload_summary"] =
      alert.payload_summary.has_value() ? json(*alert.payload_summary) : json(nullptr);
  return out;
}

json health_row_json(const store::HealthRepo* repo, const std::string& camera_id) {
  json out{{"camera_id", camera_id}, {"state", "unknown"}};
  if (repo == nullptr) {
    return out;
  }
  const auto row = repo->get(camera_id);
  if (!row || !row.value().has_value()) {
    return out;
  }
  const store::CameraHealthRow& health = row.value().value();
  out["state"] = health.state;
  out["last_frame_utc"] =
      health.last_frame_utc.has_value() ? json(*health.last_frame_utc) : json(nullptr);
  out["actual_analysis_fps"] = health.actual_analysis_fps.has_value()
                                   ? json(*health.actual_analysis_fps)
                                   : json(nullptr);
  out["reconnects"] = health.reconnects;
  out["last_error"] =
      health.last_error.has_value() ? json(core::redact::text(*health.last_error)) : json(nullptr);
  out["updated_at_utc"] = health.updated_at_utc;
  return out;
}

bool resolve_camera_url(const ApiContext& ctx, const json& camera, std::string& url_out,
                        std::string& error_out) {
  const auto stream_it = camera.find("stream");
  if (stream_it == camera.end() || !stream_it->is_object()) {
    error_out = "camera has no stream configuration";
    return false;
  }
  const json& stream = *stream_it;
  if (stream.contains("url") && stream.at("url").is_string() &&
      !stream.at("url").get<std::string>().empty()) {
    url_out = stream.at("url").get<std::string>();
    return true;
  }
  const std::string env_name = stream.value("url_env", std::string{});
  if (env_name.empty()) {
    error_out = "camera stream URL is not configured";
    return false;
  }
  const std::string value = ctx.env_lookup ? ctx.env_lookup(env_name) : std::string{};
  if (value.empty()) {
    error_out = "environment variable " + env_name + " is not set";
    return false;
  }
  url_out = value;
  return true;
}

// Validates a data-dir-relative evidence path and returns the absolute path.
bool resolve_evidence_file(const ApiContext& ctx, const std::optional<std::string>& relative,
                           std::string_view expected_root, std::filesystem::path& out) {
  if (!relative.has_value() || relative->empty()) {
    return false;
  }
  const std::filesystem::path rel(*relative);
  if (rel.is_absolute() || rel.has_root_name() || rel.has_root_directory()) {
    return false;
  }
  bool first = true;
  for (const auto& component : rel) {
    const std::string part = component.string();
    if (part == ".." || part == "." || part.empty()) {
      return false;
    }
    if (first) {
      if (part != expected_root) {
        return false;
      }
      first = false;
    }
  }
  if (first) {
    return false;
  }
  out = ctx.data_dir / rel;
  return std::filesystem::is_regular_file(out);
}

bool database_ready(const ApiContext& ctx) {
  if (ctx.db == nullptr || !ctx.db->is_open()) {
    return false;
  }
  auto statement = ctx.db->prepare("SELECT 1");
  if (!statement) {
    return false;
  }
  bool has_row = false;
  const core::Status stepped = statement.value().step(has_row);
  return stepped.ok() && has_row;
}

json system_events_json(ApiContext& ctx, std::size_t limit, const std::string& level_filter = {}) {
  json events = json::array();
  if (ctx.system_event_repo == nullptr || limit == 0) {
    return events;
  }
  const auto rows = ctx.system_event_repo->list_recent(std::min<std::size_t>(limit * 2 + 50, 2000));
  if (!rows) {
    return events;
  }
  for (const store::SystemEventRecord& row : rows.value()) {
    if (!level_filter.empty() && row.level != level_filter) {
      continue;
    }
    json detail = nullptr;
    if (row.detail_json.has_value() && !row.detail_json->empty()) {
      try {
        detail = core::redact::json_copy(json::parse(*row.detail_json));
      } catch (const std::exception&) {
        detail = core::redact::text(*row.detail_json);
      }
    }
    events.push_back(json{{"ts_utc", row.ts_utc},
                          {"level", row.level},
                          {"component", row.component},
                          {"code", row.code},
                          {"message", core::redact::text(row.message)},
                          {"detail", std::move(detail)}});
    if (events.size() >= limit) {
      break;
    }
  }
  return events;
}

json system_health_json(ApiContext& ctx) {
  const bool db_ok = database_ready(ctx);
  const bool config_ok = ctx.config != nullptr && ctx.config->version() > 0;
  const json document = ctx.config != nullptr ? ctx.config->effective_document() : json::object();
  json health;
  health["status"] = (db_ok && config_ok) ? "ok" : "degraded";
  health["version"] = ctx.version;
  health["uptime_s"] = uptime_seconds(ctx);
  health["time_utc"] = now_utc(ctx);

  json components;
  components["database"] = json{{"ok", db_ok}};
  components["config"] = json{{"ok", config_ok},
                              {"version", ctx.config != nullptr ? ctx.config->version() : 0}};
  components["http"] = json{{"ok", true}};

  std::map<std::string, std::string> camera_states;
  if (ctx.health_repo != nullptr) {
    if (const auto rows = ctx.health_repo->list(); rows) {
      for (const auto& row : rows.value()) {
        camera_states[row.camera_id] = row.state;
      }
    }
  }
  int total_cameras = 0;
  int online_cameras = 0;
  if (document.contains("cameras") && document.at("cameras").is_array()) {
    for (const auto& camera : document.at("cameras")) {
      if (!camera.is_object() || !camera.value("enabled", false)) {
        continue;
      }
      ++total_cameras;
      const auto it = camera_states.find(camera.value("id", std::string{}));
      if (it != camera_states.end() && it->second == "streaming") {
        ++online_cameras;
      }
    }
  }
  components["cameras"] = json{{"total", total_cameras},
                               {"online", online_cameras},
                               {"offline", total_cameras - online_cameras}};

  json evidence;
  json chain = json::array();
  if (ctx.evidence_service != nullptr) {
    for (const auto& codec : ctx.evidence_service->codec_chain()) {
      chain.push_back(codec);
    }
    evidence["disk_usage_ratio"] = ctx.evidence_service->disk_usage();
    evidence["active_sessions"] = ctx.evidence_service->active_session_count();
  }
  evidence["codec_chain"] = std::move(chain);
  components["evidence"] = std::move(evidence);

  json alerts;
  int pending = 0;
  if (ctx.alert_repo != nullptr) {
    if (const auto count = ctx.alert_repo->count_pending(); count) {
      pending = count.value();
    }
  }
  alerts["outbox_pending"] = pending;
  components["alerts"] = std::move(alerts);

  json verification{{"mode", "off"}, {"available", false}};
  if (ctx.verification_service != nullptr) {
    const verify::VerificationConfig config = ctx.verification_service->config();
    verification["mode"] = std::string(verify::to_string(config.mode));
    verification["available"] = ctx.verification_service->available();
    verification["min_severity"] = config.min_severity;
    verification["max_per_camera_per_minute"] = config.max_per_camera_per_minute;
    verification["max_per_day"] = config.max_per_day;
  }
  components["verification"] = std::move(verification);

  const core::ProcessStats process_stats = core::sample_process_stats();
  std::error_code size_ec;
  const auto file_size_or_zero = [&size_ec](const std::filesystem::path& path) {
    size_ec.clear();
    const auto size = std::filesystem::file_size(path, size_ec);
    return size_ec ? 0ULL : static_cast<unsigned long long>(size);
  };
  components["system"] =
      json{{"rss_mb", process_stats.rss_mb},
           {"cpu_percent", process_stats.cpu_percent},
           {"db_size_bytes", file_size_or_zero(ctx.data_dir / "sentinel.db")},
           {"log_size_bytes",
            file_size_or_zero(ctx.data_dir / "logs" / "sentinel.log")}};
  health["components"] = std::move(components);
  if (ctx.metrics != nullptr) {
    health["metrics"] = json::parse(ctx.metrics->snapshot_json().dump());
  }
  return health;
}

json version_json(const ApiContext& ctx, const json& document) {
  json out;
  out["name"] = "Safe Sentinel";
  out["version"] = ctx.version;
  out["build"] = core::version::full_version_string();
  out["api_version"] = "v1";
  out["site_name"] = site_name_of(document);
  out["site_timezone"] = site_timezone_of(document);
  std::string active_model;
  if (document.contains("runtime") && document.at("runtime").is_object()) {
    const auto& runtime = document.at("runtime");
    if (runtime.contains("inference") && runtime.at("inference").is_object()) {
      active_model = runtime.at("inference").value("model_id", std::string{});
    }
  }
  json models = json::array();
  if (document.contains("models") && document.at("models").is_object()) {
    for (const auto& [model_id, entry] : document.at("models").items()) {
      if (!entry.is_object()) {
        continue;
      }
      std::string sha = entry.value("sha256", std::string{});
      if (sha.size() > 12U) {
        sha = sha.substr(0, 12U) + "…";
      }
      models.push_back(json{{"id", model_id},
                            {"family", entry.value("family", std::string{})},
                            {"license", entry.value("license", std::string{})},
                            {"sha256_prefix", sha},
                            {"active", model_id == active_model}});
    }
  }
  out["models"] = std::move(models);
  out["licenses"] =
      json::array({"D-FINE Nano: Apache-2.0", "FFmpeg libav: LGPL-2.1+ (dynamic link)",
                   "OpenH264 (via FFmpeg libopenh264): BSD-2-Clause", "OpenCV: Apache-2.0",
                   "ONNX Runtime: MIT", "SQLite: public domain", "libsodium: ISC",
                   "cpp-httplib: MIT", "nlohmann/json: MIT", "spdlog: MIT"});
  return out;
}

std::string compact_timestamp(std::int64_t utc_ms) {
  std::string text = core::format_utc_ms(utc_ms);  // 2026-01-01T12:00:00.000Z
  std::string out;
  for (const char ch : text) {
    if (std::isalnum(static_cast<unsigned char>(ch)) != 0) {
      out.push_back(ch);
    }
  }
  return out;
}

// JSON body wrappers for config endpoints: accepts either a raw config
// document or {"document": {...}, "note": "..."}.
json unwrap_config_document(json& body, std::string& note) {
  if (body.contains("document") && body.at("document").is_object() &&
      (body.size() == 1U || (body.size() == 2U && body.contains("note")))) {
    if (body.contains("note") && body.at("note").is_string()) {
      note = body.at("note").get<std::string>();
    }
    return body.at("document");
  }
  return body;
}

bool load_config_body_or_draft(const httplib::Request& req, httplib::Response& res,
                               ApiContext& ctx, json& document_out, std::string& note_out) {
  if (req.body.empty()) {
    const auto draft = ctx.config->draft();
    if (!draft.has_value()) {
      set_error(res, 400, "invalid_argument",
                "no draft is saved; provide a configuration document in the request body");
      return false;
    }
    document_out = *draft;
    return true;
  }
  json body;
  if (!parse_json_object(req, res, body)) {
    return false;
  }
  document_out = unwrap_config_document(body, note_out);
  if (!document_out.is_object()) {
    set_error(res, 400, "invalid_argument", "configuration must be a JSON object");
    return false;
  }
  return true;
}

void apply_result_response(httplib::Response& res, const ConfigApplyResult& result,
                           const ApiContext& ctx) {
  if (result.ok) {
    set_json(res, 200, json{{"ok", true}, {"config_version", result.version}});
    return;
  }
  if (result.error_code == ErrorCode::validation_error && result.report.is_object()) {
    const json report = json::parse(result.report.dump());
    json body{{"ok", false},
              {"errors", report.value("errors", json::array())},
              {"warnings", report.value("warnings", json::array())},
              {"config_version", ctx.config != nullptr ? ctx.config->version() : 0}};
    set_json(res, 422, body);
    return;
  }
  set_error(res, status_for(result.error_code), core::to_string(result.error_code), result.error);
}

}  // namespace

void register_routes(httplib::Server& server, ApiContext& ctx) {
  // -------------------------------------------------------------------------
  // Static HTML entry pages
  // -------------------------------------------------------------------------
  const auto serve_html = [&ctx](const std::string& name, httplib::Response& res) {
    const std::filesystem::path path = ctx.web_root / name;
    std::string content;
    if (ctx.web_root.empty() || !read_binary(path, content)) {
      set_error(res, 503, "ui_unavailable",
                "web UI assets are missing; expected " + name + " under the configured web root");
      return;
    }
    res.status = 200;
    res.set_header("Cache-Control", "no-cache");
    res.set_content(content, "text/html; charset=utf-8");
  };
  server.Get("/", [serve_html](const httplib::Request&, httplib::Response& res) {
    serve_html("index.html", res);
  });
  server.Get("/guard", [serve_html](const httplib::Request&, httplib::Response& res) {
    serve_html("guard.html", res);
  });
  server.Get("/live", [serve_html](const httplib::Request&, httplib::Response& res) {
    serve_html("live.html", res);
  });

  // -------------------------------------------------------------------------
  // Health and first-run setup
  // -------------------------------------------------------------------------
  server.Get("/api/health", [&ctx](const httplib::Request&, httplib::Response& res) {
    set_json(res, 200, json{{"status", "ok"},
                            {"version", ctx.version},
                            {"uptime_s", uptime_seconds(ctx)},
                            {"time_utc", now_utc(ctx)}});
  });

  server.Get("/api/health/ready", [&ctx](const httplib::Request&, httplib::Response& res) {
    const bool db_ok = database_ready(ctx);
    const bool config_ok = ctx.config != nullptr && ctx.config->version() > 0;
    const bool ready = db_ok && config_ok;
    set_json(res, ready ? 200 : 503,
             json{{"ready", ready},
                  {"checks", json{{"database", db_ok}, {"config", config_ok}, {"http", true}}}});
  });

  server.Get("/api/setup/status", [&ctx](const httplib::Request&, httplib::Response& res) {
    const bool setup_required = ctx.auth != nullptr && ctx.auth->setup_required();
    set_json(res, 200, json{{"setup_required", setup_required}, {"version", ctx.version}});
  });

  server.Post("/api/setup", [&ctx](const httplib::Request& req, httplib::Response& res) {
    if (ctx.auth == nullptr || ctx.config == nullptr) {
      set_error(res, 503, "service_unavailable", "setup is not available");
      return;
    }
    json body;
    if (!parse_json_object(req, res, body)) {
      return;
    }
    std::string token = body.value("token", std::string{});
    if (token.empty()) {
      token = req.get_header_value("X-Setup-Token");
    }
    const std::string username = body.value("username", std::string("admin"));
    const std::string password = body.value("password", std::string{});
    const core::Status created =
        ctx.auth->create_initial_admin(token, username, password, client_ip(req));
    if (!created) {
      set_status_error(res, created.error());
      return;
    }
    std::string warning;
    const std::string site_name = body.value("site_name", std::string{});
    const std::string timezone = body.value("timezone", std::string{});
    if (!site_name.empty() || !timezone.empty()) {
      json document = ctx.config->effective_document();
      if (!document.contains("site") || !document.at("site").is_object()) {
        document["site"] = json::object();
      }
      if (!site_name.empty()) {
        document["site"]["name"] = site_name;
      }
      if (!timezone.empty()) {
        document["site"]["timezone"] = timezone;
      }
      const ConfigApplyResult applied = ctx.config->apply(document, username, "setup",
                                                          "initial setup");
      if (!applied.ok) {
        warning = "site settings were not applied: " + applied.error;
      }
    }
    json response{{"ok", true},
                  {"user", json{{"username", username}, {"role", "admin"}}},
                  {"config_version", ctx.config->version()},
                  {"setup_required", false}};
    if (!warning.empty()) {
      response["warning"] = warning;
    }
    set_json(res, 201, response);
  });

  // -------------------------------------------------------------------------
  // Authentication
  // -------------------------------------------------------------------------
  server.Post("/api/auth/login", [&ctx](const httplib::Request& req, httplib::Response& res) {
    if (ctx.auth == nullptr) {
      set_error(res, 503, "service_unavailable", "authentication is not available");
      return;
    }
    json body;
    if (!parse_json_object(req, res, body)) {
      return;
    }
    const std::string username = body.value("username", std::string{});
    const std::string password = body.value("password", std::string{});
    const auto logged_in = ctx.auth->login(username, password, client_ip(req));
    if (!logged_in) {
      set_status_error(res, logged_in.error());
      return;
    }
    set_session_cookies(res, ctx, logged_in.value().session_token, logged_in.value().csrf_token);
    set_json(res, 200,
             json{{"ok", true},
                  {"user", json{{"id", logged_in.value().user.id},
                                {"username", logged_in.value().user.username},
                                {"role", std::string(to_string(logged_in.value().user.role))}}},
                  {"csrf_token", logged_in.value().csrf_token},
                  {"setup_required", false}});
  });

  server.Post("/api/auth/logout", [&ctx](const httplib::Request& req, httplib::Response& res) {
    const auto context = require_auth(req, res, ctx, Role::viewer, /*check_csrf=*/true);
    if (!context) {
      return;
    }
    const std::string token = cookie_value(req, kSessionCookie);
    (void)ctx.auth->logout(token, context->user.username);
    clear_session_cookies(res, ctx);
    set_json(res, 200, json{{"ok", true}});
  });

  server.Get("/api/auth/me", [&ctx](const httplib::Request& req, httplib::Response& res) {
    const auto context = require_auth(req, res, ctx, Role::viewer, /*check_csrf=*/false);
    if (!context) {
      return;
    }
    const json document = ctx.config != nullptr ? ctx.config->effective_document() : json::object();
    set_json(res, 200,
             json{{"user", json{{"id", context->user.id},
                                {"username", context->user.username},
                                {"role", std::string(to_string(context->user.role))}}},
                  {"csrf_token", context->csrf_token},
                  {"setup_required", false},
                  {"version", ctx.version},
                  {"site_name", site_name_of(document)},
                  {"site_timezone", site_timezone_of(document)}});
  });

  server.Post("/api/auth/password", [&ctx](const httplib::Request& req, httplib::Response& res) {
    const auto context = require_auth(req, res, ctx, Role::viewer, /*check_csrf=*/true);
    if (!context) {
      return;
    }
    json body;
    if (!parse_json_object(req, res, body)) {
      return;
    }
    const std::string current = body.value("current_password", std::string{});
    const std::string updated = body.value("new_password", std::string{});
    const core::Status changed = ctx.auth->change_password(*context, current, updated);
    if (!changed) {
      set_status_error(res, changed.error());
      return;
    }
    set_json(res, 200, json{{"ok", true}});
  });

  // -------------------------------------------------------------------------
  // User management (admin)
  // -------------------------------------------------------------------------
  server.Get("/api/users", [&ctx](const httplib::Request& req, httplib::Response& res) {
    if (!require_auth(req, res, ctx, Role::admin, /*check_csrf=*/false)) {
      return;
    }
    const auto users = ctx.auth->list_users();
    if (!users) {
      set_status_error(res, users.error());
      return;
    }
    json list = json::array();
    for (const auto& user : users.value()) {
      list.push_back(json{{"id", user.id},
                          {"username", user.username},
                          {"role", user.role},
                          {"created_at_utc", user.created_at_utc},
                          {"last_login_at_utc", user.last_login_at_utc.has_value()
                                                    ? json(*user.last_login_at_utc)
                                                    : json(nullptr)}});
    }
    set_json(res, 200, json{{"users", std::move(list)}});
  });

  server.Post("/api/users", [&ctx](const httplib::Request& req, httplib::Response& res) {
    const auto context = require_auth(req, res, ctx, Role::admin, /*check_csrf=*/true);
    if (!context) {
      return;
    }
    json body;
    if (!parse_json_object(req, res, body)) {
      return;
    }
    const std::string username = body.value("username", std::string{});
    const std::string password = body.value("password", std::string{});
    const std::string role_text = body.value("role", std::string{});
    const auto role = parse_role(role_text);
    if (!role.has_value()) {
      set_error(res, 422, "validation_error", "role must be one of: admin, operator, viewer");
      return;
    }
    const auto created = ctx.auth->create_user(username, password, role.value(),
                                               context->user.username, client_ip(req));
    if (!created) {
      set_status_error(res, created.error());
      return;
    }
    set_json(res, 201,
             json{{"ok", true},
                  {"user", json{{"id", created.value().id},
                                {"username", created.value().username},
                                {"role", std::string(to_string(created.value().role))}}}});
  });

  server.Patch(R"(/api/users/(\d+))",
               [&ctx](const httplib::Request& req, httplib::Response& res) {
                 const auto context = require_auth(req, res, ctx, Role::admin, /*check_csrf=*/true);
                 if (!context) {
                   return;
                 }
                 std::int64_t user_id = 0;
                 if (!parse_int64_text(req.matches[1].str(), user_id)) {
                   set_error(res, 400, "invalid_argument", "invalid user id");
                   return;
                 }
                 json body;
                 if (!parse_json_object(req, res, body)) {
                   return;
                 }
                 std::optional<Role> role;
                 if (body.contains("role")) {
                   const auto parsed =
                       body.at("role").is_string() ? parse_role(body.at("role").get<std::string>())
                                                   : std::nullopt;
                   if (!parsed.has_value()) {
                     set_error(res, 422, "validation_error",
                               "role must be one of: admin, operator, viewer");
                     return;
                   }
                   role = parsed;
                 }
                 std::optional<std::string> password;
                 if (body.contains("password")) {
                   if (!body.at("password").is_string()) {
                     set_error(res, 422, "validation_error", "password must be a string");
                     return;
                   }
                   password = body.at("password").get<std::string>();
                 }
                 const core::Status updated = ctx.auth->update_user(
                     user_id, role, password, *context, client_ip(req));
                 if (!updated) {
                   set_status_error(res, updated.error());
                   return;
                 }
                 set_json(res, 200, json{{"ok", true}});
               });

  server.Delete(R"(/api/users/(\d+))",
                [&ctx](const httplib::Request& req, httplib::Response& res) {
                  const auto context =
                      require_auth(req, res, ctx, Role::admin, /*check_csrf=*/true);
                  if (!context) {
                    return;
                  }
                  std::int64_t user_id = 0;
                  if (!parse_int64_text(req.matches[1].str(), user_id)) {
                    set_error(res, 400, "invalid_argument", "invalid user id");
                    return;
                  }
                  const core::Status removed =
                      ctx.auth->delete_user(user_id, *context, client_ip(req));
                  if (!removed) {
                    set_status_error(res, removed.error());
                    return;
                  }
                  set_json(res, 200, json{{"ok", true}});
                });

  // -------------------------------------------------------------------------
  // Configuration lifecycle
  // -------------------------------------------------------------------------
  server.Get("/api/config", [&ctx](const httplib::Request& req, httplib::Response& res) {
    if (!require_auth(req, res, ctx, Role::admin, /*check_csrf=*/false)) {
      return;
    }
    if (ctx.config == nullptr) {
      set_error(res, 503, "service_unavailable", "configuration service is not available");
      return;
    }
    set_json(res, 200,
             json{{"config_version", ctx.config->version()},
                  {"config", ctx.config->effective_redacted()}});
  });

  server.Get("/api/config/draft", [&ctx](const httplib::Request& req, httplib::Response& res) {
    if (!require_auth(req, res, ctx, Role::admin, /*check_csrf=*/false)) {
      return;
    }
    const auto draft = ctx.config->draft();
    set_json(res, 200,
             json{{"draft", draft.has_value() ? core::redact::json_copy(*draft) : json(nullptr)}});
  });

  server.Put("/api/config/draft", [&ctx](const httplib::Request& req, httplib::Response& res) {
    const auto context = require_auth(req, res, ctx, Role::admin, /*check_csrf=*/true);
    if (!context) {
      return;
    }
    json body;
    if (!parse_json_object(req, res, body)) {
      return;
    }
    std::string note;
    const json document = unwrap_config_document(body, note);
    if (!document.is_object()) {
      set_error(res, 400, "invalid_argument", "configuration must be a JSON object");
      return;
    }
    const core::Status saved = ctx.config->save_draft(document);
    if (!saved) {
      set_status_error(res, saved.error());
      return;
    }
    set_json(res, 200, json{{"ok", true}});
  });

  server.Delete("/api/config/draft", [&ctx](const httplib::Request& req, httplib::Response& res) {
    const auto context = require_auth(req, res, ctx, Role::admin, /*check_csrf=*/true);
    if (!context) {
      return;
    }
    (void)ctx.config->clear_draft();
    set_json(res, 200, json{{"ok", true}});
  });

  server.Post("/api/config/validate", [&ctx](const httplib::Request& req, httplib::Response& res) {
    const auto context = require_auth(req, res, ctx, Role::admin, /*check_csrf=*/true);
    if (!context) {
      return;
    }
    json document;
    std::string note;
    if (!load_config_body_or_draft(req, res, ctx, document, note)) {
      return;
    }
    const auto report = ctx.config->validate(document);
    if (!report) {
      set_status_error(res, report.error());
      return;
    }
    set_json(res, 200, json::parse(report.value().dump()));
  });

  server.Post("/api/config/apply", [&ctx](const httplib::Request& req, httplib::Response& res) {
    const auto context = require_auth(req, res, ctx, Role::admin, /*check_csrf=*/true);
    if (!context) {
      return;
    }
    json document;
    std::string note;
    if (!load_config_body_or_draft(req, res, ctx, document, note)) {
      return;
    }
    if (note.empty()) {
      note = query_param(req, "note");
    }
    const ConfigApplyResult result = ctx.config->apply(document, context->user.username, "ui", note);
    if (result.ok) {
      audit_action(ctx, context->user.username, "config.apply",
                   json{{"version", result.version}, {"source", result.source},
                        {"note", note}},
                   req);
    }
    apply_result_response(res, result, ctx);
  });

  server.Get("/api/config/history", [&ctx](const httplib::Request& req, httplib::Response& res) {
    if (!require_auth(req, res, ctx, Role::admin, /*check_csrf=*/false)) {
      return;
    }
    const auto history = ctx.config->history(200);
    if (!history) {
      set_status_error(res, history.error());
      return;
    }
    json versions = json::array();
    for (const auto& record : history.value()) {
      versions.push_back(json{{"version", record.version},
                              {"applied_at_utc", record.applied_at_utc},
                              {"actor", record.actor},
                              {"source", record.source},
                              {"note", record.note.has_value() ? json(*record.note)
                                                               : json(nullptr)}});
    }
    set_json(res, 200, json{{"versions", std::move(versions)}});
  });

  server.Post(R"(/api/config/rollback/(\d+))",
              [&ctx](const httplib::Request& req, httplib::Response& res) {
                const auto context = require_auth(req, res, ctx, Role::admin, /*check_csrf=*/true);
                if (!context) {
                  return;
                }
                std::int64_t version = 0;
                if (!parse_int64_text(req.matches[1].str(), version)) {
                  set_error(res, 400, "invalid_argument", "invalid configuration version");
                  return;
                }
                const ConfigApplyResult result =
                    ctx.config->rollback(static_cast<int>(version), context->user.username);
                if (result.ok) {
                  audit_action(ctx, context->user.username, "config.rollback",
                               json{{"version", result.version}, {"target_version", version}}, req);
                }
                apply_result_response(res, result, ctx);
              });

  server.Get("/api/config/export", [&ctx](const httplib::Request& req, httplib::Response& res) {
    const auto context = require_auth(req, res, ctx, Role::admin, /*check_csrf=*/false);
    if (!context) {
      return;
    }
    audit_action(ctx, context->user.username, "config.export", json::object(), req);
    res.status = 200;
    res.set_header("Content-Disposition",
                   "attachment; filename=\"sentinel-config-redacted.json\"");
    res.set_content(ctx.config->export_redacted_text(), kJsonContentType);
  });

  server.Post("/api/config/import", [&ctx](const httplib::Request& req, httplib::Response& res) {
    const auto context = require_auth(req, res, ctx, Role::admin, /*check_csrf=*/true);
    if (!context) {
      return;
    }
    json body;
    if (!parse_json_object(req, res, body)) {
      return;
    }
    std::string note;
    const json document = unwrap_config_document(body, note);
    const ConfigApplyResult result =
        ctx.config->import_config(document, context->user.username);
    if (result.ok) {
      audit_action(ctx, context->user.username, "config.import",
                   json{{"version", result.version}}, req);
    }
    apply_result_response(res, result, ctx);
  });

  server.Get("/api/schemas/site-config",
             [&ctx](const httplib::Request& req, httplib::Response& res) {
               if (!require_auth(req, res, ctx, Role::admin, /*check_csrf=*/false)) {
                 return;
               }
               res.status = 200;
               res.set_content(std::string(core::config::builtin_schema_text()),
                               kJsonContentType);
             });

  // -------------------------------------------------------------------------
  // Cameras, preview and snapshots
  // -------------------------------------------------------------------------
  server.Get("/api/cameras", [&ctx](const httplib::Request& req, httplib::Response& res) {
    if (!require_auth(req, res, ctx, Role::viewer, /*check_csrf=*/false)) {
      return;
    }
    const json document = ctx.config != nullptr ? ctx.config->effective_document() : json::object();
    json cameras = json::array();
    if (document.contains("cameras") && document.at("cameras").is_array()) {
      for (const auto& camera : document.at("cameras")) {
        if (!camera.is_object()) {
          continue;
        }
        const std::string camera_id = camera.value("id", std::string{});
        const json* stream =
            camera.contains("stream") && camera.at("stream").is_object() ? &camera.at("stream")
                                                                        : nullptr;
        const bool has_url = stream != nullptr &&
                             ((stream->contains("url") && stream->at("url").is_string() &&
                               !stream->at("url").get<std::string>().empty()) ||
                              (stream->contains("url_env") && stream->at("url_env").is_string() &&
                               !stream->at("url_env").get<std::string>().empty()));
        json stream_summary{{"transport", stream != nullptr ? stream->value("transport", "tcp") : "tcp"},
                            {"analysis_width", stream != nullptr ? stream->value("analysis_width", 1280) : 1280},
                            {"analysis_height", stream != nullptr ? stream->value("analysis_height", 720) : 720},
                            {"url_env", stream != nullptr ? stream->value("url_env", std::string{}) : std::string{}},
                            {"has_url", has_url}};
        cameras.push_back(json{
            {"id", camera_id},
            {"name", camera.value("name", camera_id)},
            {"enabled", camera.value("enabled", false)},
            {"stream", std::move(stream_summary)},
            {"zone_count", camera.contains("zones") && camera.at("zones").is_array()
                               ? camera.at("zones").size()
                               : 0U},
            {"rule_count", camera.contains("rules") && camera.at("rules").is_array()
                               ? camera.at("rules").size()
                               : 0U},
            {"health", health_row_json(ctx.health_repo, camera_id)}});
      }
    }
    set_json(res, 200, json{{"cameras", std::move(cameras)}});
  });

  server.Post("/api/cameras/discover", [&ctx](const httplib::Request& req,
                                             httplib::Response& res) {
    const auto context = require_auth(req, res, ctx, Role::admin, /*check_csrf=*/true);
    if (!context) {
      return;
    }
    json body;
    if (!parse_json_object(req, res, body)) {
      return;
    }
    const double timeout_seconds =
        body.contains("timeout_seconds") && body.at("timeout_seconds").is_number()
            ? body.at("timeout_seconds").get<double>()
            : 2.0;
    const int timeout_ms =
        static_cast<int>(std::clamp(timeout_seconds, 0.2, 5.0) * 1000.0);
    onvif::OnvifDiscoveryOptions options;
    options.timeout_ms = timeout_ms;
    const auto discovered = onvif::discover(options);
    audit_action(ctx, context->user.username, "camera.discover",
                 json{{"ok", discovered.ok()},
                      {"count", discovered.ok() ? discovered.value().size() : 0U}}, req);
    if (!discovered) {
      set_json(res, 200, json{{"ok", false},
                              {"error", core::redact::text(discovered.error().message)}});
      return;
    }
    json devices = json::array();
    for (const onvif::DiscoveredDevice& device : discovered.value()) {
      devices.push_back(json{{"endpoint_reference", device.endpoint_reference},
                             {"xaddr", device.xaddr},
                             {"xaddrs", device.xaddrs},
                             {"name", device.name},
                             {"location", device.location},
                             {"types", device.types},
                             {"scopes", device.scopes}});
    }
    set_json(res, 200, json{{"ok", true}, {"devices", std::move(devices)}});
  });

  server.Post("/api/cameras/onvif/probe", [&ctx](const httplib::Request& req,
                                                  httplib::Response& res) {
    const auto context = require_auth(req, res, ctx, Role::admin, /*check_csrf=*/true);
    if (!context) {
      return;
    }
    json body;
    if (!parse_json_object(req, res, body)) {
      return;
    }
    const std::string device_url = trim_copy_text(
        body.contains("device_url") && body.at("device_url").is_string()
            ? body.at("device_url").get<std::string>()
            : (body.contains("xaddr") && body.at("xaddr").is_string()
                   ? body.at("xaddr").get<std::string>()
                   : std::string{}));
    if (device_url.empty()) {
      set_error(res, 422, "validation_error", "device_url is required");
      return;
    }
    const std::string username =
        body.contains("username") && body.at("username").is_string()
            ? body.at("username").get<std::string>()
            : std::string{};
    const std::string password =
        body.contains("password") && body.at("password").is_string()
            ? body.at("password").get<std::string>()
            : std::string{};
    const std::string profile_token =
        body.contains("profile_token") && body.at("profile_token").is_string()
            ? body.at("profile_token").get<std::string>()
            : std::string{};
    if (username.size() > 128 || password.size() > 256 || profile_token.size() > 128) {
      set_error(res, 422, "validation_error", "ONVIF credentials or profile token are too long");
      return;
    }
    const double timeout_seconds =
        body.contains("timeout_seconds") && body.at("timeout_seconds").is_number()
            ? body.at("timeout_seconds").get<double>()
            : 8.0;
    const int timeout_ms =
        static_cast<int>(std::clamp(timeout_seconds, 0.5, 20.0) * 1000.0);
    const auto probed =
        onvif::probe_device(device_url, username, password, profile_token, timeout_ms);
    const json audit_fields{{"ok", probed.ok()},
                            {"device_url", core::redact::text(device_url)}};
    audit_action(ctx, context->user.username, "camera.onvif_probe", audit_fields, req);
    if (!probed) {
      set_json(res, 200, json{{"ok", false},
                              {"error", core::redact::text(probed.error().message)}});
      return;
    }
    const onvif::OnvifProbeResult& result = probed.value();
    json profiles = json::array();
    for (const onvif::OnvifProfile& profile : result.profiles) {
      profiles.push_back(json{{"token", profile.token},
                              {"name", profile.name},
                              {"width", profile.width},
                              {"height", profile.height},
                              {"fps", profile.fps},
                              {"stream_uri", profile.stream_uri}});
    }
    set_json(res, 200,
             json{{"ok", true},
                  {"device_url", result.device_url},
                  {"media_service_url", result.media_service_url},
                  {"info", json{{"manufacturer", result.info.manufacturer},
                                {"model", result.info.model},
                                {"firmware_version", result.info.firmware_version},
                                {"serial_number", result.info.serial_number},
                                {"hardware_id", result.info.hardware_id}}},
                  {"profiles", std::move(profiles)}});
  });

  server.Post("/api/cameras/test", [&ctx](const httplib::Request& req, httplib::Response& res) {
    const auto context = require_auth(req, res, ctx, Role::admin, /*check_csrf=*/true);
    if (!context) {
      return;
    }
    json body;
    if (!parse_json_object(req, res, body)) {
      return;
    }
    const std::string url = body.value("url", std::string{});
    if (url.empty()) {
      set_error(res, 422, "validation_error", "url is required");
      return;
    }
    const std::string transport = body.value("transport", std::string("tcp"));
    const int width = body.value("width", 640);
    const int height = body.value("height", 360);
    const double timeout_seconds = body.value("timeout_seconds", 8.0);
    const int timeout_ms =
        static_cast<int>(std::clamp(timeout_seconds, 1.0, 60.0) * 1000.0);
    const auto snapshot = capture_snapshot(url, transport, width, height, timeout_ms,
                                           ctx.media_child_executable);
    audit_action(ctx, context->user.username, "camera.test",
                 json{{"ok", snapshot.ok()}}, req);
    if (!snapshot) {
      set_json(res, 200, json{{"ok", false}, {"error", core::redact::text(snapshot.error().message)}});
      return;
    }
    set_json(res, 200,
             json{{"ok", true},
                  {"width", snapshot.value().width},
                  {"height", snapshot.value().height},
                  {"snapshot_base64",
                   alert::base64_encode(std::string_view(
                       reinterpret_cast<const char*>(snapshot.value().jpeg.data()),
                       snapshot.value().jpeg.size()))}});
  });

  server.Post("/api/cameras/:id/snapshot",
              [&ctx](const httplib::Request& req, httplib::Response& res) {
                const auto context = require_auth(req, res, ctx, Role::admin, /*check_csrf=*/true);
                if (!context) {
                  return;
                }
                const std::string camera_id = req.path_params.at("id");
                const json document =
                    ctx.config != nullptr ? ctx.config->effective_document() : json::object();
                const json* camera = find_camera_json(document, camera_id);
                if (camera == nullptr) {
                  set_error(res, 404, "not_found", "camera not found");
                  return;
                }
                std::string url;
                std::string error;
                if (!resolve_camera_url(ctx, *camera, url, error)) {
                  set_error(res, 422, "configuration_error", error);
                  return;
                }
                const json* stream =
                    camera->contains("stream") && camera->at("stream").is_object()
                        ? &camera->at("stream")
                        : nullptr;
                const int width = stream != nullptr
                                      ? std::clamp(stream->value("analysis_width", 1280), 160, 1280)
                                      : 640;
                const int height = stream != nullptr
                                       ? std::clamp(stream->value("analysis_height", 720), 120, 720)
                                       : 360;
                const auto snapshot = capture_snapshot(
                    url, stream != nullptr ? stream->value("transport", "tcp") : "tcp", width,
                    height, 10'000, ctx.media_child_executable);
                if (!snapshot) {
                  set_error(res, 502, "capture_failed", core::redact::text(snapshot.error().message));
                  return;
                }
                audit_action(ctx, context->user.username, "camera.snapshot",
                             json{{"camera_id", camera_id}}, req);
                res.status = 200;
                res.set_header("Cache-Control", "no-store");
                res.set_content(
                    std::string(reinterpret_cast<const char*>(snapshot.value().jpeg.data()),
                                snapshot.value().jpeg.size()),
                    "image/jpeg");
              });

  server.Get(R"(/api/cameras/([^/]+)/preview\.jpg)",
             [&ctx](const httplib::Request& req, httplib::Response& res) {
               if (!require_auth(req, res, ctx, Role::viewer, /*check_csrf=*/false)) {
                 return;
               }
               const std::string camera_id = req.matches[1].str();
               const json document =
                   ctx.config != nullptr ? ctx.config->effective_document() : json::object();
               if (find_camera_json(document, camera_id) == nullptr) {
                 set_error(res, 404, "not_found", "camera not found");
                 return;
               }
               if (ctx.previews == nullptr) {
                 set_error(res, 503, "service_unavailable", "preview cache is not available");
                 return;
               }
               const auto frame = ctx.previews->get(camera_id);
               if (!frame.has_value()) {
                 set_error(res, 404, "not_found", "no preview available yet; try again shortly");
                 return;
               }
               res.status = 200;
               res.set_header("Cache-Control", "no-store");
               res.set_content(frame->jpeg, "image/jpeg");
             });

  // Smooth live dashboard video stream (clean frames, MJPEG multipart) and
  // decoupled overlay metadata updated at analysis_fps. Encoding only runs
  // while at least one authenticated viewer is connected.
  server.Get(R"(/api/cameras/([^/]+)/live\.mjpg)",
             [&ctx](const httplib::Request& req, httplib::Response& res) {
               if (!require_auth(req, res, ctx, Role::viewer, /*check_csrf=*/false)) {
                 return;
               }
               const std::string camera_id = req.matches[1].str();
               const json document =
                   ctx.config != nullptr ? ctx.config->effective_document() : json::object();
               if (find_camera_json(document, camera_id) == nullptr) {
                 set_error(res, 404, "not_found", "camera not found");
                 return;
               }
               if (ctx.previews == nullptr) {
                 set_error(res, 503, "service_unavailable", "live stream is not available");
                 return;
               }
               PreviewHub* hub = ctx.previews;
               if (!hub->try_acquire_live_stream()) {
                 set_error(res, 503, "service_unavailable", "live stream capacity reached");
                 return;
               }
               hub->add_live_viewer(camera_id);
               auto last_seq = std::make_shared<std::uint64_t>(0);
               res.status = 200;
               res.set_header("Cache-Control", "no-store");
               res.set_header("Pragma", "no-cache");
               res.set_header("X-Accel-Buffering", "no");
               res.set_chunked_content_provider(
                   "multipart/x-mixed-replace; boundary=ssframe",
                   [hub, camera_id, last_seq](std::size_t, httplib::DataSink& sink) {
                     LiveFrame frame;
                     if (!hub->wait_live(camera_id, *last_seq, 500, frame)) {
                       return hub->live_viewers(camera_id) > 0;
                     }
                     *last_seq = frame.seq;
                     const std::string header =
                         "--ssframe\r\nContent-Type: image/jpeg\r\nContent-Length: " +
                         std::to_string(frame.jpeg.size()) + "\r\n\r\n";
                     if (!sink.write(header.data(), header.size())) {
                       return false;
                     }
                     if (!sink.write(frame.jpeg.data(), frame.jpeg.size())) {
                       return false;
                     }
                     return sink.write("\r\n", 2);
                   },
                   [hub, camera_id](bool) {
                     hub->remove_live_viewer(camera_id);
                     hub->release_live_stream();
                   });
             });

  // One HTTP connection multiplexes live frames for every camera on the
  // dashboard page (avoids the browser's ~6 HTTP/1.1 connections per origin
  // limit when a site has more cameras).
  server.Get("/api/live/stream.mjpg", [&ctx](const httplib::Request& req,
                                             httplib::Response& res) {
    if (!require_auth(req, res, ctx, Role::viewer, /*check_csrf=*/false)) {
      return;
    }
    if (ctx.previews == nullptr) {
      set_error(res, 503, "service_unavailable", "live stream is not available");
      return;
    }
    const json document =
        ctx.config != nullptr ? ctx.config->effective_document() : json::object();
    const std::string requested = req.get_param_value("cameras");
    std::vector<std::string> camera_ids;
    std::size_t start = 0;
    while (start <= requested.size()) {
      const std::size_t comma = requested.find(',', start);
      const std::size_t end = comma == std::string::npos ? requested.size() : comma;
      const std::string id = requested.substr(start, end - start);
      if (!id.empty() && find_camera_json(document, id) == nullptr) {
        set_error(res, 404, "not_found", "camera not found: " + id);
        return;
      }
      if (!id.empty() &&
          std::find(camera_ids.begin(), camera_ids.end(), id) == camera_ids.end()) {
        camera_ids.push_back(id);
      }
      if (comma == std::string::npos) {
        break;
      }
      start = comma + 1;
    }
    if (camera_ids.empty()) {
      set_error(res, 422, "validation_error", "cameras query parameter is required");
      return;
    }
    if (camera_ids.size() > 32U) {
      set_error(res, 422, "validation_error", "too many cameras requested");
      return;
    }
    PreviewHub* hub = ctx.previews;
    if (!hub->try_acquire_live_stream()) {
      set_error(res, 503, "service_unavailable", "live stream capacity reached");
      return;
    }
    for (const std::string& id : camera_ids) {
      hub->add_live_viewer(id);
    }
    auto last_seq = std::make_shared<std::map<std::string, std::uint64_t>>();
    for (const std::string& id : camera_ids) {
      (*last_seq)[id] = 0;
    }
    res.status = 200;
    res.set_header("Cache-Control", "no-store");
    res.set_header("Pragma", "no-cache");
    res.set_header("X-Accel-Buffering", "no");
    res.set_chunked_content_provider(
        "multipart/x-mixed-replace; boundary=ssframe",
        [hub, camera_ids, last_seq](std::size_t, httplib::DataSink& sink) {
          std::vector<std::pair<std::string, LiveFrame>> frames;
          if (!hub->wait_live_any(camera_ids, *last_seq, 1000, frames)) {
            return false;  // hub shutdown
          }
          if (frames.empty()) {
            for (const std::string& camera_id : camera_ids) {
              if (hub->live_viewers(camera_id) > 0) {
                return true;  // idle wait timed out; keep connection alive
              }
            }
            return false;
          }
          for (auto& [camera_id, frame] : frames) {
            (*last_seq)[camera_id] = frame.seq;
            const std::string header =
                "--ssframe\r\nContent-Type: image/jpeg\r\nContent-Length: " +
                std::to_string(frame.jpeg.size()) +
                "\r\nX-Camera-Id: " + camera_id +
                "\r\nX-Frame-Seq: " + std::to_string(frame.seq) + "\r\n\r\n";
            if (!sink.write(header.data(), header.size()) ||
                !sink.write(frame.jpeg.data(), frame.jpeg.size()) ||
                !sink.write("\r\n", 2)) {
              return false;
            }
          }
          return true;
        },
        [hub, camera_ids](bool) {
          for (const std::string& id : camera_ids) {
            hub->remove_live_viewer(id);
          }
          hub->release_live_stream();
        });
  });

  server.Get(R"(/api/cameras/([^/]+)/live/overlay)",
             [&ctx](const httplib::Request& req, httplib::Response& res) {
               if (!require_auth(req, res, ctx, Role::viewer, /*check_csrf=*/false)) {
                 return;
               }
               const std::string camera_id = req.matches[1].str();
               const json document =
                   ctx.config != nullptr ? ctx.config->effective_document() : json::object();
               if (find_camera_json(document, camera_id) == nullptr) {
                 set_error(res, 404, "not_found", "camera not found");
                 return;
               }
               if (ctx.previews == nullptr) {
                 set_error(res, 503, "service_unavailable", "live overlay is not available");
                 return;
               }
               res.set_header("Cache-Control", "no-store");
               const std::optional<std::string> overlay = ctx.previews->overlay(camera_id);
               if (overlay.has_value()) {
                 res.status = 200;
                 res.set_content(*overlay, kJsonContentType);
                 return;
               }
               res.status = 200;
               res.set_content(
                   json{{"camera_id", camera_id},
                        {"boxes", json::array()},
                        {"zones", json::array()}}
                       .dump(),
                   kJsonContentType);
             });

  server.Get("/api/cameras/:id/health",
             [&ctx](const httplib::Request& req, httplib::Response& res) {
               if (!require_auth(req, res, ctx, Role::viewer, /*check_csrf=*/false)) {
                 return;
               }
               const std::string camera_id = req.path_params.at("id");
               const json document =
                   ctx.config != nullptr ? ctx.config->effective_document() : json::object();
               if (find_camera_json(document, camera_id) == nullptr) {
                 set_error(res, 404, "not_found", "camera not found");
                 return;
               }
               set_json(res, 200, health_row_json(ctx.health_repo, camera_id));
             });

  // -------------------------------------------------------------------------
  // Events and evidence
  // -------------------------------------------------------------------------
  server.Get("/api/events/stats", [&ctx](const httplib::Request& req, httplib::Response& res) {
    if (!require_auth(req, res, ctx, Role::viewer, /*check_csrf=*/false)) {
      return;
    }
    if (ctx.event_repo == nullptr) {
      set_error(res, 503, "service_unavailable", "event store is not available");
      return;
    }
    const auto days = size_param(req, "days", 7, 1, 90, res);
    if (!days) {
      return;
    }
    const auto stats = ctx.event_repo->stats(static_cast<int>(*days), now_utc(ctx));
    if (!stats) {
      set_status_error(res, stats.error());
      return;
    }
    json by_rule = json::array();
    for (const auto& [rule_id, count] : stats.value().by_rule) {
      by_rule.push_back(json{{"rule_id", rule_id}, {"count", count}});
    }
    json by_day = json::array();
    for (const auto& [date, count] : stats.value().by_day) {
      by_day.push_back(json{{"date", date}, {"count", count}});
    }
    set_json(res, 200,
             json{{"total", stats.value().total},
                  {"active", stats.value().active},
                  {"unreviewed", stats.value().unreviewed},
                  {"since_days", stats.value().since_days},
                  {"by_severity", stats.value().by_severity},
                  {"by_rule", std::move(by_rule)},
                  {"by_day", std::move(by_day)}});
  });

  server.Get("/api/events", [&ctx](const httplib::Request& req, httplib::Response& res) {
    if (!require_auth(req, res, ctx, Role::viewer, /*check_csrf=*/false)) {
      return;
    }
    if (ctx.event_repo == nullptr) {
      set_error(res, 503, "service_unavailable", "event store is not available");
      return;
    }
    const auto limit = size_param(req, "limit", 50, 1, 200, res);
    if (!limit) {
      return;
    }
    const auto offset = size_param(req, "offset", 0, 0, 1'000'000, res);
    if (!offset) {
      return;
    }
    store::EventQuery query;
    query.limit = *limit;
    query.offset = *offset;
    const std::string camera = first_param(req, "camera_id", "camera");
    if (!camera.empty()) {
      query.camera_id = camera;
    }
    const std::string zone = first_param(req, "zone_id", "zone");
    if (!zone.empty()) {
      query.zone_id = zone;
    }
    const std::string rule = first_param(req, "rule_id", "rule");
    if (!rule.empty()) {
      query.rule_id = rule;
    }
    const std::string severity = query_param(req, "severity");
    if (!severity.empty()) {
      query.severity = severity;
    }
    const std::string state = query_param(req, "event_state");
    if (!state.empty()) {
      query.event_state = state;
    }
    const std::string operator_status = query_param(req, "operator_status");
    if (!operator_status.empty()) {
      query.operator_status = operator_status;
    }
    const std::string status = query_param(req, "status");
    if (!status.empty() && status != "all") {
      if (status == "active" || status == "closed") {
        query.event_state = status;
      } else if (status == "unreviewed" || status == "confirmed" ||
                 status == "false_positive" || status == "authorized" ||
                 status == "uncertain") {
        query.operator_status = status;
      } else {
        set_error(res, 400, "invalid_argument",
                  "status must be active, closed, unreviewed, confirmed, false_positive, "
                  "authorized or uncertain");
        return;
      }
    }
    const auto normalize_time = [](std::string text, bool end_of_day,
                                   std::string& out) -> bool {
      if (text.size() == 10U) {
        text += end_of_day ? "T23:59:59.999Z" : "T00:00:00.000Z";
      }
      const auto parsed = core::parse_utc_ms(text);
      if (!parsed) {
        return false;
      }
      out = core::format_utc_ms(parsed.value());
      return true;
    };
    const std::string from = query_param(req, "from");
    if (!from.empty()) {
      std::string normalized;
      if (!normalize_time(from, false, normalized)) {
        set_error(res, 400, "invalid_argument", "invalid 'from' timestamp");
        return;
      }
      query.from_utc = normalized;
    }
    const std::string to = query_param(req, "to");
    if (!to.empty()) {
      std::string normalized;
      if (!normalize_time(to, true, normalized)) {
        set_error(res, 400, "invalid_argument", "invalid 'to' timestamp");
        return;
      }
      query.to_utc = normalized;
    }

    const auto listed = ctx.event_repo->list_filtered(query);
    if (!listed) {
      set_status_error(res, listed.error());
      return;
    }
    const auto total = ctx.event_repo->count_filtered(query);
    if (!total) {
      set_status_error(res, total.error());
      return;
    }
    const json document = ctx.config != nullptr ? ctx.config->effective_document() : json::object();
    json events = json::array();
    for (const auto& event : listed.value()) {
      events.push_back(event_json(ctx, document, event));
    }
    set_json(res, 200, json{{"events", std::move(events)},
                            {"total", total.value()},
                            {"limit", query.limit},
                            {"offset", query.offset}});
  });

  server.Get(R"(/api/events/([^/]+))", [&ctx](const httplib::Request& req,
                                               httplib::Response& res) {
    if (!require_auth(req, res, ctx, Role::viewer, /*check_csrf=*/false)) {
      return;
    }
    const std::string event_id = req.matches[1].str();
    if (!valid_id(event_id)) {
      set_error(res, 404, "not_found", "event not found");
      return;
    }
    const auto fetched = ctx.event_repo->get(event_id);
    if (!fetched) {
      set_status_error(res, fetched.error());
      return;
    }
    if (!fetched.value().has_value()) {
      set_error(res, 404, "not_found", "event not found");
      return;
    }
    const json document = ctx.config != nullptr ? ctx.config->effective_document() : json::object();
    json payload = event_json(ctx, document, fetched.value().value());
    json feedback = json::array();
    if (const auto rows = ctx.event_repo->list_feedback(event_id); rows) {
      for (const auto& row : rows.value()) {
        feedback.push_back(json{{"verdict", row.verdict},
                                {"note", row.note.has_value() ? json(*row.note) : json(nullptr)},
                                {"actor", row.actor},
                                {"created_at_utc", row.created_at_utc}});
      }
    }
    payload["feedback"] = std::move(feedback);
    set_json(res, 200, payload);
  });

  server.Post(R"(/api/events/([^/]+)/feedback)",
              [&ctx](const httplib::Request& req, httplib::Response& res) {
                const auto context =
                    require_auth(req, res, ctx, Role::watchman, /*check_csrf=*/true);
                if (!context) {
                  return;
                }
                const std::string event_id = req.matches[1].str();
                if (!valid_id(event_id)) {
                  set_error(res, 404, "not_found", "event not found");
                  return;
                }
                json body;
                if (!parse_json_object(req, res, body)) {
                  return;
                }
                const std::string verdict = body.value("verdict", std::string{});
                if (verdict != "confirmed" && verdict != "false_positive" &&
                    verdict != "authorized" && verdict != "uncertain") {
                  set_error(res, 422, "validation_error",
                            "verdict must be confirmed, false_positive, authorized or uncertain");
                  return;
                }
                const auto fetched = ctx.event_repo->get(event_id);
                if (!fetched) {
                  set_status_error(res, fetched.error());
                  return;
                }
                if (!fetched.value().has_value()) {
                  set_error(res, 404, "not_found", "event not found");
                  return;
                }
                const std::string now = now_utc(ctx);
                std::optional<std::string> note;
                if (body.contains("note") && body.at("note").is_string()) {
                  note = body.at("note").get<std::string>();
                  if (note->empty()) {
                    note.reset();
                  }
                }
                std::optional<std::string> acknowledged_at;
                std::optional<std::string> acknowledged_by;
                if (verdict == "confirmed" || verdict == "authorized") {
                  acknowledged_at = now;
                  acknowledged_by = context->user.username;
                }
                const core::Status updated = ctx.event_repo->set_operator_status(
                    event_id, verdict, acknowledged_at, acknowledged_by, now);
                if (!updated) {
                  set_status_error(res, updated.error());
                  return;
                }
                store::EventFeedbackRecord record;
                record.event_id = event_id;
                record.verdict = verdict;
                record.note = note;
                record.actor = context->user.username;
                record.created_at_utc = now;
                (void)ctx.event_repo->insert_feedback(record);
                audit_action(ctx, context->user.username, "event.feedback",
                             json{{"event_id", event_id}, {"verdict", verdict}}, req);
                set_json(res, 200,
                         json{{"ok", true},
                              {"event_id", event_id},
                              {"operator_status", verdict},
                              {"acknowledged_at_utc",
                               acknowledged_at.has_value() ? json(*acknowledged_at) : json(nullptr)},
                              {"acknowledged_by",
                               acknowledged_by.has_value() ? json(*acknowledged_by) : json(nullptr)}});
              });

  server.Post(R"(/api/events/([^/]+)/ack)",
              [&ctx](const httplib::Request& req, httplib::Response& res) {
                const auto context =
                    require_auth(req, res, ctx, Role::watchman, /*check_csrf=*/true);
                if (!context) {
                  return;
                }
                const std::string event_id = req.matches[1].str();
                if (!valid_id(event_id)) {
                  set_error(res, 404, "not_found", "event not found");
                  return;
                }
                json body;
                if (!parse_json_object(req, res, body)) {
                  return;
                }
                const std::string action = body.value("action", std::string{});
                std::string status;
                if (action == "checked") {
                  status = "confirmed";
                } else if (action == "authorized") {
                  status = "authorized";
                } else {
                  set_error(res, 422, "validation_error", "action must be 'checked' or 'authorized'");
                  return;
                }
                const auto fetched = ctx.event_repo->get(event_id);
                if (!fetched) {
                  set_status_error(res, fetched.error());
                  return;
                }
                if (!fetched.value().has_value()) {
                  set_error(res, 404, "not_found", "event not found");
                  return;
                }
                const std::string reason_code = body.value("reason_code", std::string{});
                const std::string note = body.value("note", std::string{});
                std::string feedback_note;
                if (!reason_code.empty() && !note.empty()) {
                  feedback_note = reason_code + ": " + note;
                } else if (!reason_code.empty()) {
                  feedback_note = reason_code;
                } else {
                  feedback_note = note;
                }
                const std::string now = now_utc(ctx);
                const core::Status updated = ctx.event_repo->set_operator_status(
                    event_id, status, now, context->user.username, now);
                if (!updated) {
                  set_status_error(res, updated.error());
                  return;
                }
                store::EventFeedbackRecord record;
                record.event_id = event_id;
                record.verdict = status;
                if (!feedback_note.empty()) {
                  record.note = feedback_note;
                }
                record.actor = context->user.username;
                record.created_at_utc = now;
                (void)ctx.event_repo->insert_feedback(record);
                audit_action(ctx, context->user.username, "event.ack",
                             json{{"event_id", event_id},
                                  {"action", action},
                                  {"reason_code", reason_code}},
                             req);
                set_json(res, 200, json{{"ok", true},
                                        {"event_id", event_id},
                                        {"action", action},
                                        {"operator_status", status},
                                        {"acknowledged_at_utc", now},
                                        {"acknowledged_by", context->user.username}});
              });

  server.Get(R"(/api/events/([^/]+)/snapshot)",
             [&ctx](const httplib::Request& req, httplib::Response& res) {
               const auto context =
                   require_auth(req, res, ctx, Role::viewer, /*check_csrf=*/false);
               if (!context) {
                 return;
               }
               const std::string event_id = req.matches[1].str();
               if (!valid_id(event_id)) {
                 set_error(res, 404, "not_found", "event not found");
                 return;
               }
               const auto fetched = ctx.event_repo->get(event_id);
               if (!fetched) {
                 set_status_error(res, fetched.error());
                 return;
               }
               if (!fetched.value().has_value()) {
                 set_error(res, 404, "not_found", "event not found");
                 return;
               }
               const store::EventRecord& event = fetched.value().value();
               std::filesystem::path snapshot_file;
               if (!resolve_evidence_file(ctx, event.snapshot_path, "snapshots", snapshot_file)) {
                 set_error(res, 404, "not_found", "no snapshot is available for this event");
                 return;
               }
               std::string bytes;
               if (!read_binary(snapshot_file, bytes) || bytes.empty()) {
                 set_error(res, 404, "not_found", "snapshot file is missing");
                 return;
               }
               audit_action(ctx, context->user.username, "event.snapshot_download",
                            json{{"event_id", event_id}}, req);
               res.status = 200;
               res.set_header("Cache-Control", "private, max-age=60");
               res.set_header("Content-Disposition",
                              "inline; filename=\"" + event_id + ".jpg\"");
               res.set_content(bytes, "image/jpeg");
             });

  server.Get(R"(/api/events/([^/]+)/clip)",
             [&ctx](const httplib::Request& req, httplib::Response& res) {
               const auto context =
                   require_auth(req, res, ctx, Role::viewer, /*check_csrf=*/false);
               if (!context) {
                 return;
               }
               const std::string event_id = req.matches[1].str();
               if (!valid_id(event_id)) {
                 set_error(res, 404, "not_found", "event not found");
                 return;
               }
               const auto fetched = ctx.event_repo->get(event_id);
               if (!fetched) {
                 set_status_error(res, fetched.error());
                 return;
               }
               if (!fetched.value().has_value()) {
                 set_error(res, 404, "not_found", "event not found");
                 return;
               }
               const store::EventRecord& event = fetched.value().value();
               std::filesystem::path clip_file;
               if (!resolve_evidence_file(ctx, event.clip_path, "clips", clip_file)) {
                 set_error(res, 404, "not_found", "no clip is available for this event");
                 return;
               }
               std::string extension = clip_file.extension().string();
               std::transform(extension.begin(), extension.end(), extension.begin(),
                              [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
               const std::string mime =
                   extension == ".mp4" ? "video/mp4"
                   : extension == ".avi" ? "video/x-msvideo"
                                         : "application/octet-stream";
               audit_action(ctx, context->user.username, "event.clip_download",
                            json{{"event_id", event_id}}, req);
               // Leave res.status unset so cpp-httplib answers Range requests
               // with 206 Partial Content for browser <video> seeking.
               res.set_header("Accept-Ranges", "bytes");
               res.set_header("Cache-Control", "private, max-age=60");
               res.set_header("Content-Disposition",
                              "inline; filename=\"" + event_id + extension + "\"");
               res.set_file_content(clip_file.string(), mime);
             });

  // -------------------------------------------------------------------------
  // Guard Co-Pilot
  // -------------------------------------------------------------------------
  server.Get("/api/guard/overview", [&ctx](const httplib::Request& req, httplib::Response& res) {
    if (!require_auth(req, res, ctx, Role::watchman, /*check_csrf=*/false)) {
      return;
    }
    if (ctx.event_repo == nullptr || ctx.health_repo == nullptr || ctx.config == nullptr) {
      set_error(res, 503, "service_unavailable", "guard services are not available");
      return;
    }
    const json document = ctx.config->effective_document();
    std::optional<double> disk_ratio;
    if (ctx.evidence_service != nullptr) {
      disk_ratio = ctx.evidence_service->disk_usage();
    }
    set_json(res, 200,
             build_guard_overview(document, *ctx.event_repo, *ctx.health_repo, now_ms(ctx),
                                  disk_ratio));
  });

  server.Get("/api/live/overview", [&ctx](const httplib::Request& req, httplib::Response& res) {
    if (!require_auth(req, res, ctx, Role::viewer, /*check_csrf=*/false)) {
      return;
    }
    if (ctx.event_repo == nullptr || ctx.health_repo == nullptr || ctx.config == nullptr) {
      set_error(res, 503, "service_unavailable", "live overview is not available");
      return;
    }
    const json document = ctx.config->effective_document();
    std::optional<double> disk_ratio;
    if (ctx.evidence_service != nullptr) {
      disk_ratio = ctx.evidence_service->disk_usage();
    }
    set_json(res, 200,
             build_guard_overview(document, *ctx.event_repo, *ctx.health_repo, now_ms(ctx),
                                  disk_ratio));
  });

  server.Get("/api/notifications", [&ctx](const httplib::Request& req, httplib::Response& res) {
    if (!require_auth(req, res, ctx, Role::viewer, /*check_csrf=*/false)) {
      return;
    }
    if (ctx.event_repo == nullptr || ctx.config == nullptr) {
      set_error(res, 503, "service_unavailable", "notifications are not available");
      return;
    }
    set_json(res, 200,
             build_notifications(ctx.config->effective_document(), *ctx.event_repo,
                                 now_ms(ctx)));
  });

  server.Get("/api/guard/shift-summary",
             [&ctx](const httplib::Request& req, httplib::Response& res) {
               if (!require_auth(req, res, ctx, Role::watchman, /*check_csrf=*/false)) {
                 return;
               }
               if (ctx.event_repo == nullptr || ctx.config == nullptr) {
                 set_error(res, 503, "service_unavailable", "shift summary is not available");
                 return;
               }
               set_json(res, 200,
                        build_guard_shift_summary(ctx.config->effective_document(),
                                                  *ctx.event_repo, now_ms(ctx)));
             });

  // -------------------------------------------------------------------------
  // Alert outbox
  // -------------------------------------------------------------------------
  server.Get("/api/alerts/outbox", [&ctx](const httplib::Request& req, httplib::Response& res) {
    if (!require_auth(req, res, ctx, Role::admin, /*check_csrf=*/false)) {
      return;
    }
    if (ctx.alert_repo == nullptr) {
      set_error(res, 503, "service_unavailable", "alert outbox is not available");
      return;
    }
    const auto limit = size_param(req, "limit", 100, 1, 500, res);
    if (!limit) {
      return;
    }
    const std::string status = query_param(req, "status");
    const std::string channel = query_param(req, "channel_id");
    const auto rows = ctx.alert_repo->list_filtered(
        status.empty() ? std::nullopt : std::optional<std::string>(status),
        channel.empty() ? std::nullopt : std::optional<std::string>(channel), *limit);
    if (!rows) {
      set_status_error(res, rows.error());
      return;
    }
    json alerts = json::array();
    for (const auto& row : rows.value()) {
      alerts.push_back(alert_json(row));
    }
    int pending = 0;
    if (const auto count = ctx.alert_repo->count_pending(); count) {
      pending = count.value();
    }
    set_json(res, 200, json{{"alerts", std::move(alerts)}, {"pending", pending}});
  });

  server.Post("/api/alerts/test", [&ctx](const httplib::Request& req, httplib::Response& res) {
    const auto context = require_auth(req, res, ctx, Role::admin, /*check_csrf=*/true);
    if (!context) {
      return;
    }
    if (ctx.alert_dispatcher == nullptr) {
      set_error(res, 503, "service_unavailable", "alert dispatcher is not available");
      return;
    }
    json body;
    if (!parse_json_object(req, res, body)) {
      return;
    }
    const std::string channel_id = body.value("channel_id", std::string{});
    if (channel_id.empty()) {
      set_error(res, 422, "validation_error", "channel_id is required");
      return;
    }
    const alert::AlertTestResult result = ctx.alert_dispatcher->test_channel(channel_id);
    audit_action(ctx, context->user.username, "alert.test",
                 json{{"channel_id", channel_id}, {"ok", result.ok}}, req);
    set_json(res, 200, json{{"ok", result.ok},
                            {"status", result.status},
                            {"http_status", result.http_status},
                            {"error", result.error}});
  });

  server.Post(R"(/api/alerts/(\d+)/retry)",
              [&ctx](const httplib::Request& req, httplib::Response& res) {
                const auto context = require_auth(req, res, ctx, Role::admin, /*check_csrf=*/true);
                if (!context) {
                  return;
                }
                if (ctx.alert_repo == nullptr) {
                  set_error(res, 503, "service_unavailable", "alert outbox is not available");
                  return;
                }
                std::int64_t alert_id = 0;
                if (!parse_int64_text(req.matches[1].str(), alert_id)) {
                  set_error(res, 400, "invalid_argument", "invalid alert id");
                  return;
                }
                const auto existing = ctx.alert_repo->get(alert_id);
                if (!existing) {
                  set_status_error(res, existing.error());
                  return;
                }
                if (!existing.value().has_value()) {
                  set_error(res, 404, "not_found", "alert not found");
                  return;
                }
                const core::Status requeued = ctx.alert_repo->requeue(alert_id, now_utc(ctx));
                if (!requeued) {
                  set_status_error(res, requeued.error());
                  return;
                }
                audit_action(ctx, context->user.username, "alert.retry",
                             json{{"alert_id", alert_id}}, req);
                set_json(res, 200, json{{"ok", true}, {"id", alert_id}, {"status", "pending"}});
              });

  // -------------------------------------------------------------------------
  // Baseline coverage / reset (Phase 6, Section 6.9 / 18.2)
  // -------------------------------------------------------------------------
  server.Get("/api/baseline/coverage", [&ctx](const httplib::Request& req,
                                              httplib::Response& res) {
    if (!require_auth(req, res, ctx, Role::viewer, /*check_csrf=*/false)) {
      return;
    }
    if (ctx.baseline_service == nullptr) {
      const json document =
          ctx.config != nullptr ? ctx.config->effective_document() : json::object();
      bool enabled = true;
      if (document.contains("runtime") && document.at("runtime").is_object()) {
        const auto& runtime = document.at("runtime");
        if (runtime.contains("baseline") && runtime.at("baseline").is_object()) {
          enabled = runtime.at("baseline").value("enabled", true);
        }
      }
      set_json(res, 200,
               json{{"enabled", enabled},
                    {"coverage", json::array()},
                    {"coverage_ratio", 0.0},
                    {"coverage_percent", 0.0},
                    {"summary", json{{"entries", 0}, {"warmed", 0}, {"warming_up", 0},
                                     {"disabled", 0}}},
                    {"note", "Baseline service is not available."}});
      return;
    }
    const baseline::BaselineCoverageReport report = ctx.baseline_service->coverage();
    json entries = json::array();
    int warmed_entries = 0;
    int warming_entries = 0;
    int disabled_entries = 0;
    for (const baseline::BaselineCoverageEntry& entry : report.entries) {
      json item{{"camera_id", entry.camera_id},
                {"zone_id", entry.zone_id},
                {"zone_name", entry.zone_name},
                {"class_name", entry.class_name},
                {"zone_hash", entry.zone_hash},
                {"state", entry.state},
                {"warmup_day", entry.warmup_day},
                {"warmup_days", entry.warmup_days},
                {"samples", entry.samples},
                {"min_samples", entry.min_samples},
                {"buckets_expected", entry.buckets_expected},
                {"buckets", entry.buckets},
                {"buckets_warmed", entry.buckets_warmed},
                {"coverage", entry.coverage},
                {"first_seen_utc", entry.first_seen_utc.has_value()
                                       ? json(*entry.first_seen_utc)
                                       : json(nullptr)},
                {"last_updated_utc", entry.last_updated_utc.has_value()
                                         ? json(*entry.last_updated_utc)
                                         : json(nullptr)}};
      if (entry.state == "warmed") {
        ++warmed_entries;
      } else if (entry.state == "disabled") {
        ++disabled_entries;
      } else {
        ++warming_entries;
      }
      entries.push_back(std::move(item));
    }
    set_json(res, 200,
             json{{"enabled", report.enabled},
                  {"warmup_days", report.warmup_days},
                  {"min_samples_per_bucket", report.min_samples_per_bucket},
                  {"coverage", std::move(entries)},
                  {"coverage_ratio", report.coverage},
                  {"coverage_percent", report.coverage * 100.0},
                  {"summary", json{{"entries", report.entries.size()},
                                   {"warmed", warmed_entries},
                                   {"warming_up", warming_entries},
                                   {"disabled", disabled_entries}}}});
  });

  server.Post("/api/baseline/reset", [&ctx](const httplib::Request& req,
                                            httplib::Response& res) {
    const auto context = require_auth(req, res, ctx, Role::admin, /*check_csrf=*/true);
    if (!context) {
      return;
    }
    std::string scope = "all";
    std::string camera_id;
    std::string zone_id;
    if (!req.body.empty()) {
      json body;
      if (!parse_json_object(req, res, body)) {
        return;
      }
      if (body.contains("scope")) {
        if (!body.at("scope").is_string()) {
          set_error(res, 422, "validation_error", "scope must be a string");
          return;
        }
        scope = body.at("scope").get<std::string>();
      }
      if (body.contains("camera_id")) {
        if (!body.at("camera_id").is_string()) {
          set_error(res, 422, "validation_error", "camera_id must be a string");
          return;
        }
        camera_id = body.at("camera_id").get<std::string>();
      }
      if (body.contains("zone_id")) {
        if (!body.at("zone_id").is_string()) {
          set_error(res, 422, "validation_error", "zone_id must be a string");
          return;
        }
        zone_id = body.at("zone_id").get<std::string>();
      }
    }
    if (scope != "all" && scope != "camera" && scope != "zone") {
      set_error(res, 422, "validation_error", "scope must be 'all', 'camera' or 'zone'");
      return;
    }
    if (scope == "camera" && camera_id.empty()) {
      set_error(res, 422, "validation_error", "camera_id is required for scope 'camera'");
      return;
    }
    if (scope == "zone" && zone_id.empty()) {
      set_error(res, 422, "validation_error", "zone_id is required for scope 'zone'");
      return;
    }
    if (ctx.baseline_service == nullptr) {
      set_error(res, 503, "service_unavailable", "baseline service is not available");
      return;
    }
    const auto reset = ctx.baseline_service->reset(scope, camera_id, zone_id);
    if (!reset) {
      set_status_error(res, reset.error());
      return;
    }
    const json counts{{"stats_rows", reset.value().stats_rows},
                      {"window_rows", reset.value().window_rows},
                      {"meta_rows", reset.value().meta_rows}};
    json audit_detail{{"scope", scope}, {"reset", counts}};
    if (!camera_id.empty()) {
      audit_detail["camera_id"] = camera_id;
    }
    if (!zone_id.empty()) {
      audit_detail["zone_id"] = zone_id;
    }
    audit_action(ctx, context->user.username, "baseline.reset", audit_detail, req);
    json response{{"ok", true}, {"scope", scope}, {"reset", counts}};
    if (!camera_id.empty()) {
      response["camera_id"] = camera_id;
    }
    if (!zone_id.empty()) {
      response["zone_id"] = zone_id;
    }
    set_json(res, 200, response);
  });

  // -------------------------------------------------------------------------
  // System, metrics, logs, diagnostics, backup
  // -------------------------------------------------------------------------
  server.Get("/api/system/health", [&ctx](const httplib::Request& req, httplib::Response& res) {
    if (!require_auth(req, res, ctx, Role::viewer, /*check_csrf=*/false)) {
      return;
    }
    set_json(res, 200, system_health_json(ctx));
  });

  server.Get("/api/metrics", [&ctx](const httplib::Request& req, httplib::Response& res) {
    if (!require_auth(req, res, ctx, Role::admin, /*check_csrf=*/false)) {
      return;
    }
    set_json(res, 200,
             json{{"metrics", ctx.metrics != nullptr
                                 ? json::parse(ctx.metrics->snapshot_json().dump())
                                 : json::object()},
                  {"uptime_s", uptime_seconds(ctx)},
                  {"time_utc", now_utc(ctx)}});
  });

  server.Get("/api/system/events", [&ctx](const httplib::Request& req, httplib::Response& res) {
    if (!require_auth(req, res, ctx, Role::admin, /*check_csrf=*/false)) {
      return;
    }
    const auto limit = size_param(req, "limit", 100, 1, 500, res);
    if (!limit) {
      return;
    }
    const std::string level = query_param(req, "level");
    if (!level.empty() && level != "debug" && level != "info" && level != "warn" &&
        level != "error" && level != "critical") {
      set_error(res, 400, "invalid_argument",
                "level must be debug, info, warn, error or critical");
      return;
    }
    const json events = system_events_json(ctx, *limit, level);
    set_json(res, 200, json{{"events", events}, {"count", events.size()}});
  });

  server.Get("/api/system/logs", [&ctx](const httplib::Request& req, httplib::Response& res) {
    if (!require_auth(req, res, ctx, Role::admin, /*check_csrf=*/false)) {
      return;
    }
    const auto limit = size_param(req, "limit", 200, 1, 2000, res);
    if (!limit) {
      return;
    }
    int min_level = 0;
    const std::string level_text = query_param(req, "level");
    if (!level_text.empty()) {
      core::LogLevel level = core::LogLevel::trace;
      if (!core::parse_log_level(level_text, level)) {
        set_error(res, 400, "invalid_argument",
                  "level must be trace, debug, info, warn, error or critical");
        return;
      }
      min_level = static_cast<int>(level);
    }
    const std::filesystem::path log_file = ctx.data_dir / "logs" / "sentinel.log";
    // Bounded reverse tail scan: at most 4 MiB is read regardless of log size.
    constexpr std::size_t kMaxLogTailBytes = 4U * 1024U * 1024U;
    const std::string content = read_file_tail(log_file, kMaxLogTailBytes);
    std::vector<std::string_view> lines;
    std::size_t pos = 0;
    while (pos < content.size()) {
      std::size_t end = content.find('\n', pos);
      if (end == std::string::npos) {
        end = content.size();
      }
      std::string_view line(content.data() + pos, end - pos);
      if (!line.empty() && line.back() == '\r') {
        line.remove_suffix(1);
      }
      if (!line.empty()) {
        lines.push_back(line);
      }
      pos = end + 1;
    }
    std::deque<json> selected;
    for (std::size_t i = lines.size(); i-- > 0;) {
      try {
        json record = json::parse(lines[i]);
        if (!record.is_object()) {
          continue;
        }
        if (min_level > 0) {
          core::LogLevel line_level = core::LogLevel::trace;
          const std::string text = record.value("level", std::string("info"));
          if (!core::parse_log_level(text, line_level) ||
              static_cast<int>(line_level) < min_level) {
            continue;
          }
        }
        selected.push_front(std::move(record));
        if (selected.size() >= *limit) {
          break;
        }
      } catch (const std::exception&) {
        continue;
      }
    }
    json records = json::array();
    for (auto& record : selected) {
      records.push_back(std::move(record));
    }
    const std::size_t record_count = records.size();
    set_json(res, 200, json{{"lines", std::move(records)},
                            {"file", "logs/sentinel.log"},
                            {"count", record_count}});
  });

  server.Get("/api/system/diagnostics",
             [&ctx](const httplib::Request& req, httplib::Response& res) {
               const auto context = require_auth(req, res, ctx, Role::admin, /*check_csrf=*/false);
               if (!context) {
                 return;
               }
               const json document =
                   ctx.config != nullptr ? ctx.config->effective_document() : json::object();
               const std::int64_t now = now_ms(ctx);
               std::vector<ZipEntry> entries;
               entries.push_back(ZipEntry{
                   "config.json",
                   ctx.config != nullptr ? ctx.config->export_redacted_text() : "{}\n"});
               entries.push_back(ZipEntry{
                   "version.json",
                   json{{"version", ctx.version},
                        {"build", core::version::full_version_string()},
                        {"schema_version", "1.0"},
                        {"generated_at_utc", core::format_utc_ms(now)}}
                       .dump(2) +
                       "\n"});
               entries.push_back(ZipEntry{"health.json", system_health_json(ctx).dump(2) + "\n"});
               entries.push_back(ZipEntry{
                   "metrics.json",
                   ctx.metrics != nullptr ? ctx.metrics->snapshot_json().dump(2) + "\n" : "{}\n"});
               json event_metadata = json::array();
               if (ctx.event_repo != nullptr) {
                 store::EventQuery query;
                 query.limit = 100;
                 if (const auto listed = ctx.event_repo->list_filtered(query); listed) {
                   for (const auto& event : listed.value()) {
                     event_metadata.push_back(json{
                         {"event_id", event.id},
                         {"camera_id", event.camera_id},
                         {"zone_id", event.zone_id.has_value() ? json(*event.zone_id)
                                                               : json(nullptr)},
                         {"rule_id", event.rule_id},
                         {"rule_name", event.rule_name},
                         {"severity", event.severity},
                         {"event_state", event.event_state},
                         {"operator_status", event.operator_status},
                         {"started_at_utc", event.started_at_utc},
                         {"closed_at_utc", event.closed_at_utc.has_value()
                                               ? json(*event.closed_at_utc)
                                               : json(nullptr)},
                         {"clip_status", event.clip_status},
                         {"model_id", event.model_id.has_value() ? json(*event.model_id)
                                                                 : json(nullptr)}});
                   }
                 }
               }
               entries.push_back(ZipEntry{"events.json", event_metadata.dump(2) + "\n"});
               entries.push_back(ZipEntry{
                   "system_events.json", system_events_json(ctx, 200).dump(2) + "\n"});
               json models_json;
               models_json["models"] = document.contains("models") ? document.at("models")
                                                                     : json::object();
               // Bound every potentially large diagnostics input so the request
               // worker cannot be blocked indefinitely by a huge file or DB row.
               constexpr std::size_t kMaxManifestBytes = 256U * 1024U;
               bool manifest_truncated = false;
               models_json["manifest"] = read_text_bounded(
                   ctx.data_dir / "models" / "manifest.json", kMaxManifestBytes,
                   manifest_truncated);
               models_json["manifest_truncated"] = manifest_truncated;
               entries.push_back(ZipEntry{"models.json", models_json.dump(2) + "\n"});
               constexpr std::size_t kMaxLogBytes = 200U * 1024U;
               std::string log_content =
                   read_file_tail(ctx.data_dir / "logs" / "sentinel.log", kMaxLogBytes);
               entries.push_back(ZipEntry{"logs/sentinel.log", std::move(log_content)});
               const std::string archive = build_zip(entries);
               audit_action(ctx, context->user.username, "system.diagnostics",
                            json{{"bytes", archive.size()}}, req);
               res.status = 200;
               res.set_header("Content-Disposition",
                              "attachment; filename=\"sentinel-diagnostics-" +
                                  compact_timestamp(now) + ".zip\"");
               res.set_content(archive, "application/zip");
             });

  server.Post("/api/system/backup", [&ctx](const httplib::Request& req, httplib::Response& res) {
    const auto context = require_auth(req, res, ctx, Role::admin, /*check_csrf=*/true);
    if (!context) {
      return;
    }
    if (ctx.db == nullptr || ctx.config == nullptr) {
      set_error(res, 503, "service_unavailable", "backup is not available");
      return;
    }
    const std::int64_t now = now_ms(ctx);
    const std::string stamp = compact_timestamp(now);
    const std::filesystem::path temp_dir = ctx.data_dir / "tmp" / ("backup_" + stamp);
    std::error_code ec;
    std::filesystem::remove_all(temp_dir, ec);
    std::filesystem::create_directories(temp_dir, ec);
    const auto fail = [&](std::string_view message) {
      std::error_code cleanup;
      std::filesystem::remove_all(temp_dir, cleanup);
      set_error(res, 500, "backup_failed", message);
    };
    if (ec) {
      fail("cannot create backup staging directory");
      return;
    }
    std::filesystem::permissions(temp_dir, std::filesystem::perms::owner_all,
                                 std::filesystem::perm_options::replace, ec);
    ec.clear();
    const std::filesystem::path db_backup = temp_dir / "sentinel.db";
    const core::Status backed_up = ctx.db->backup_to(db_backup);
    if (!backed_up) {
      fail("database backup failed: " + backed_up.error().message);
      return;
    }
    const json document = ctx.config->effective_document();
    json models_json{{"models", document.contains("models") ? document.at("models") : json::object()}};
    const std::string manifest = read_text_or_empty(ctx.data_dir / "models" / "manifest.json");
    if (!manifest.empty()) {
      models_json["manifest"] = manifest;
    }
    const std::string backup_meta =
        json{{"created_at_utc", core::format_utc_ms(now)},
             {"config_version", ctx.config->version()},
             {"schema_version", "1.0"},
             {"version", ctx.version}}
            .dump(2) +
        "\n";
    // Stream entries straight from disk into a private temporary ZIP; the
    // database is never loaded into memory as one contiguous buffer.
    std::vector<ZipSource> sources;
    sources.push_back(ZipSource{"sentinel.db", {}, db_backup});
    sources.push_back(
        ZipSource{"configs/sentinel.json", ctx.config->export_redacted_text(), {}});
    sources.push_back(ZipSource{"models/manifest.json", models_json.dump(2) + "\n", {}});
    sources.push_back(ZipSource{"backup_meta.json", backup_meta, {}});
    const std::filesystem::path archive_path =
        ctx.data_dir / "backup" / ("sentinel-" + stamp + ".zip");
    std::string suffix;
    if (const auto random = core::crypto::random_hex(8)) {
      suffix = random.value();
    } else {
      suffix = std::to_string(now);
    }
    const std::filesystem::path temp_archive =
        archive_path.parent_path() / (".sentinel-backup-" + stamp + "-" + suffix + ".tmp");
    const core::Status staged =
        core::write_file_atomic(temp_archive, std::string_view{}, /*owner_only=*/true);
    if (!staged) {
      fail("cannot create backup archive staging file: " + staged.error().message);
      return;
    }
    const auto built = build_zip_file(temp_archive, sources);
    if (!built) {
      std::error_code cleanup;
      std::filesystem::remove(temp_archive, cleanup);
      fail("cannot build backup archive: " + built.error().message);
      return;
    }
    const core::Status archive_written =
        core::replace_file_atomic(temp_archive, archive_path);
    if (!archive_written) {
      std::error_code cleanup;
      std::filesystem::remove(temp_archive, cleanup);
      fail("cannot write backup archive: " + archive_written.error().message);
      return;
    }
    prune_backup_archives(archive_path.parent_path(), kBackupRetentionCount);
    std::filesystem::remove_all(temp_dir, ec);
    audit_action(ctx, context->user.username, "system.backup",
                 json{{"archive", archive_path.filename().string()},
                      {"bytes", built.value()}},
                 req);
    res.status = 200;
    res.set_header("Content-Disposition",
                   "attachment; filename=\"sentinel-backup-" + stamp + ".zip\"");
    res.set_file_content(archive_path.string(), "application/zip");
  });

  server.Post("/api/system/restore", [&ctx](const httplib::Request& req, httplib::Response& res) {
    const auto context = require_auth(req, res, ctx, Role::admin, /*check_csrf=*/true);
    if (!context) {
      return;
    }
    if (req.body.empty()) {
      set_error(res, 400, "invalid_argument", "backup archive body is required");
      return;
    }
    const auto entries = read_zip(req.body);
    if (!entries) {
      set_error(res, 422, "validation_error", "invalid backup archive: " + entries.error().message);
      return;
    }
    const std::string dry_run_text = query_param(req, "dry_run");
    const bool dry_run = dry_run_text != "0" && dry_run_text != "false";
    std::vector<std::string> files;
    bool has_db = false;
    bool has_config = false;
    for (const auto& entry : entries.value()) {
      files.push_back(entry.name);
      if (entry.name == "sentinel.db") {
        has_db = entry.data.size() >= 16U && entry.data.rfind("SQLite format 3", 0) == 0;
      }
      if (entry.name == "configs/sentinel.json") {
        try {
          has_config = json::parse(entry.data).is_object();
        } catch (const std::exception&) {
          has_config = false;
        }
      }
    }
    if (!has_db || !has_config) {
      set_error(res, 422, "validation_error",
                "archive must contain a valid sentinel.db and configs/sentinel.json");
      return;
    }
    audit_action(ctx, context->user.username, "system.restore",
                 json{{"dry_run", dry_run}, {"files", files.size()}}, req);
    if (!dry_run) {
      set_error(res, 409, "conflict",
                "live restore is not supported; stop the service, replace the data directory "
                "contents from the archive, then start the service again");
      return;
    }
    set_json(res, 200,
             json{{"ok", true},
                  {"dry_run", true},
                  {"files", files},
                  {"note", "Archive is valid. To restore, stop the service, replace the data "
                           "directory contents from the archive, then start the service."}});
  });

  server.Get("/api/system/version", [&ctx](const httplib::Request& req, httplib::Response& res) {
    if (!require_auth(req, res, ctx, Role::viewer, /*check_csrf=*/false)) {
      return;
    }
    const json document = ctx.config != nullptr ? ctx.config->effective_document() : json::object();
    set_json(res, 200, version_json(ctx, document));
  });
}

}  // namespace sentinel::api
