#include "desktop/desktop_policy.hpp"

#include <gtest/gtest.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <random>
#include <string>

#ifndef _WIN32
#include <sys/stat.h>
#endif

using sentinel::desktop::compute_origin;
using sentinel::desktop::is_guard_url;
using sentinel::desktop::is_safe_external_url;
using sentinel::desktop::merge_window_settings_json;
using sentinel::desktop::parse_window_settings_json;
using sentinel::desktop::read_window_settings_file;
using sentinel::desktop::same_origin;
using sentinel::desktop::save_window_settings_file;
using sentinel::desktop::WindowSettings;

namespace {

class TempDir {
 public:
  explicit TempDir(const std::string& tag) {
    std::random_device device;
    const auto stamp = std::chrono::high_resolution_clock::now().time_since_epoch().count();
    path_ = std::filesystem::temp_directory_path() /
            ("sentinel_desktop_" + tag + "_" + std::to_string(stamp) + "_" +
             std::to_string(device()));
    std::filesystem::create_directories(path_);
  }
  ~TempDir() {
    std::error_code ec;
    std::filesystem::remove_all(path_, ec);
  }
  TempDir(const TempDir&) = delete;
  TempDir& operator=(const TempDir&) = delete;
  const std::filesystem::path& path() const { return path_; }

 private:
  std::filesystem::path path_;
};

std::string read_text(const std::filesystem::path& path) {
  std::ifstream stream(path, std::ios::binary);
  return std::string(std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>());
}

}  // namespace

TEST(DesktopPolicyTest, ComputesCanonicalOriginsAndRejectsPrefixSpoofing) {
  EXPECT_EQ(compute_origin("HTTPS://Example.COM:8443/path?x=1#frag"),
            "https://example.com:8443");
  EXPECT_EQ(compute_origin("http://127.0.0.1:8080"), "http://127.0.0.1:8080");
  EXPECT_TRUE(compute_origin("http://127.0.0.1:8080/?x=1").size() > 0U);
  EXPECT_TRUE(compute_origin("not a url").empty());
  EXPECT_TRUE(compute_origin("http://").empty());
  EXPECT_TRUE(compute_origin("ftp://example.com").empty() == false);

  const std::string origin = "http://127.0.0.1:8080";
  EXPECT_TRUE(same_origin(origin, "http://127.0.0.1:8080/"));
  EXPECT_TRUE(same_origin(origin, "HTTP://127.0.0.1:8080/guard"));
  EXPECT_TRUE(same_origin(origin, "http://127.0.0.1:8080?x=1"));
  EXPECT_TRUE(same_origin(origin, "http://127.0.0.1:8080#top"));
  EXPECT_FALSE(same_origin(origin, "http://127.0.0.1:8080.evil.test/"));
  EXPECT_FALSE(same_origin(origin, "http://127.0.0.1:80800/"));
  EXPECT_FALSE(same_origin(origin, "https://127.0.0.1:8080/"));
  EXPECT_FALSE(same_origin(origin, "http://127.0.0.1:8080@evil.test/"));
  EXPECT_FALSE(same_origin(origin, "javascript:alert(1)"));
  EXPECT_FALSE(same_origin(origin, ""));
  EXPECT_FALSE(same_origin("", "http://127.0.0.1:8080/"));

  EXPECT_TRUE(is_guard_url(origin, "http://127.0.0.1:8080/guard"));
  EXPECT_TRUE(is_guard_url(origin, "http://127.0.0.1:8080/guard/"));
  EXPECT_TRUE(is_guard_url(origin, "http://127.0.0.1:8080/guard?tab=1"));
  EXPECT_FALSE(is_guard_url(origin, "http://127.0.0.1:8080/guarded"));
  EXPECT_FALSE(is_guard_url(origin, "http://127.0.0.1:8080/admin"));
  EXPECT_FALSE(is_guard_url(origin, "http://127.0.0.1:8080.evil.test/guard"));
}

TEST(DesktopPolicyTest, ExternalUrlAllowlist) {
  EXPECT_TRUE(is_safe_external_url("https://example.com/report"));
  EXPECT_TRUE(is_safe_external_url("http://127.0.0.1:8080/help"));
  EXPECT_TRUE(is_safe_external_url("HTTPS://Example.COM/path?q=1#frag"));
  EXPECT_TRUE(is_safe_external_url("http://[::1]:8080/"));
  EXPECT_TRUE(is_safe_external_url("mailto:security@example.com"));
  EXPECT_TRUE(is_safe_external_url("mailto:security@example.com?subject=Alert"));

  for (const char* unsafe : {
           "",
           "file:///etc/passwd",
           "javascript:alert(1)",
           "data:text/html,<script>alert(1)</script>",
           "cmd.exe /c calc",
           "ms-msdt:/id",
           "http://",
           "https://",
           "http:///path",
           "http://exa mple.com/",
           "http://example.com/\nInjected",
           "http://user:pass@example.com/",
           "http://example.com\\@evil.test/",
           "http://example.com:0/",
           "http://example.com:99999/",
           "mailto:",
           "mailto:not-an-address",
           "mailto:a@b@c",
       }) {
    EXPECT_FALSE(is_safe_external_url(unsafe)) << unsafe;
  }
  EXPECT_FALSE(is_safe_external_url(std::string(5000, 'a')));
}

TEST(DesktopPolicyTest, ParsesMergesAndValidatesWindowSettings) {
  const auto parsed = parse_window_settings_json(
      R"({"window":{"x":10,"y":20,"width":1280,"height":720,"maximized":true},"other":1})");
  ASSERT_TRUE(parsed.has_value());
  EXPECT_EQ(parsed->x, 10);
  EXPECT_EQ(parsed->y, 20);
  EXPECT_EQ(parsed->width, 1280);
  EXPECT_EQ(parsed->height, 720);
  EXPECT_TRUE(parsed->maximized);

  EXPECT_FALSE(parse_window_settings_json("").has_value());
  EXPECT_FALSE(parse_window_settings_json("not json").has_value());
  EXPECT_FALSE(parse_window_settings_json("{}").has_value());
  EXPECT_FALSE(parse_window_settings_json(R"({"window":1})").has_value());
  EXPECT_FALSE(parse_window_settings_json(
                   R"({"window":{"x":0,"y":0,"width":799,"height":600}})")
                   .has_value());
  EXPECT_FALSE(parse_window_settings_json(
                   R"({"window":{"x":0,"y":0,"width":800,"height":599}})")
                   .has_value());
  EXPECT_FALSE(parse_window_settings_json(
                   R"({"window":{"x":0,"y":0,"width":20001,"height":600}})")
                   .has_value());
  EXPECT_FALSE(parse_window_settings_json(
                   R"({"window":{"x":0,"y":0,"width":800,"height":600,"maximized":1}})")
                   .has_value());

  WindowSettings settings;
  settings.x = 100;
  settings.y = 200;
  settings.width = 1024;
  settings.height = 768;
  settings.maximized = true;
  const std::string merged = merge_window_settings_json(
      R"({"window":{"x":1,"y":2,"width":800,"height":600},"theme":"dark"})", settings);
  const auto reparsed = parse_window_settings_json(merged);
  ASSERT_TRUE(reparsed.has_value());
  EXPECT_EQ(reparsed->x, 100);
  EXPECT_EQ(reparsed->width, 1024);
  EXPECT_TRUE(merged.find("\"theme\": \"dark\"") != std::string::npos);
}

TEST(DesktopPolicyTest, SaveWindowSettingsIsAtomicOwnerOnlyAndRoundTrips) {
  TempDir dir("window_settings");
  const std::filesystem::path path = dir.path() / "desktop.json";
  WindowSettings settings;
  settings.x = 12;
  settings.y = 34;
  settings.width = 1440;
  settings.height = 900;
  settings.maximized = false;
  const auto saved = save_window_settings_file(path, settings);
  ASSERT_TRUE(saved.ok()) << saved.error().describe();
  const auto loaded = read_window_settings_file(path);
  ASSERT_TRUE(loaded.has_value());
  EXPECT_EQ(loaded->x, 12);
  EXPECT_EQ(loaded->y, 34);
  EXPECT_EQ(loaded->width, 1440);
  EXPECT_EQ(loaded->height, 900);
  EXPECT_FALSE(loaded->maximized);
#ifndef _WIN32
  struct stat info {};
  ASSERT_EQ(::stat(path.c_str(), &info), 0);
  EXPECT_EQ(static_cast<std::filesystem::perms>(info.st_mode & 0777),
            std::filesystem::perms::owner_read | std::filesystem::perms::owner_write);
#endif
  // No leftover temporary files next to the target.
  std::size_t entries = 0;
  for (const auto& entry : std::filesystem::directory_iterator(dir.path())) {
    (void)entry;
    ++entries;
  }
  EXPECT_EQ(entries, 1U);

  settings.width = 500;
  const auto invalid = save_window_settings_file(path, settings);
  EXPECT_FALSE(invalid.ok());
  EXPECT_EQ(read_window_settings_file(path)->width, 1440);

  settings.width = 1600;
  const auto overwritten = save_window_settings_file(path, settings);
  ASSERT_TRUE(overwritten.ok());
  const std::string text = read_text(path);
  EXPECT_NE(text.find("\"width\": 1600"), std::string::npos);
  EXPECT_EQ(read_window_settings_file(path)->width, 1600);
}
