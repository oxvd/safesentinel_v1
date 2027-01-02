#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

#include "core/result.hpp"

namespace sentinel::desktop {

// Canonical `scheme://authority` origin (scheme and authority lowercased), or
// an empty string when the URL has no valid hierarchical scheme/authority.
// Paths, queries and fragments are dropped.
std::string compute_origin(std::string_view url);

// True when `uri` has exactly the same scheme, host and port as `origin` and
// does not merely share a textual prefix (e.g. host.evil.com is rejected).
bool same_origin(std::string_view origin, std::string_view uri);

// True when `url` is a same-origin Guard route ("/guard", "/guard/", ...).
bool is_guard_url(std::string_view origin, std::string_view url);

// Allowlist for URLs handed to the operating system browser/mail client:
// only http, https and mailto URLs with a syntactically plausible target.
// Rejects non-http(s)/mailto schemes (file:, javascript:, data:, ...),
// control characters, whitespace and malformed/empty authorities.
bool is_safe_external_url(std::string_view url);

// Persisted main-window geometry in <per-user>/SafeSentinel/desktop.json.
struct WindowSettings {
  int x = 0;
  int y = 0;
  int width = 1240;
  int height = 800;
  bool maximized = false;
};

// Parses and validates the `window` object of a desktop settings document.
// Returns nullopt when the JSON is malformed or dimensions are out of range.
std::optional<WindowSettings> parse_window_settings_json(std::string_view json_text);

// Merges a new `window` object into an existing settings document (preserving
// unrelated top-level keys) and returns pretty-printed JSON with a newline.
std::string merge_window_settings_json(std::string_view existing_json,
                                       const WindowSettings& settings);

// Reads and validates a settings file; nullopt when missing/malformed/invalid.
std::optional<WindowSettings> read_window_settings_file(const std::filesystem::path& path);

// Atomically and durably writes updated window settings with owner-only
// permissions (0600 on POSIX, protected owner DACL on Windows). On failure the
// existing file is left untouched.
core::Status save_window_settings_file(const std::filesystem::path& path,
                                       const WindowSettings& settings);

}  // namespace sentinel::desktop
