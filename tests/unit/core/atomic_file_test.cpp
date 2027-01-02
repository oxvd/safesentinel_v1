#include "core/atomic_file.hpp"

#include <gtest/gtest.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <random>
#include <string>
#include <system_error>
#include <vector>

#ifndef _WIN32
#include <sys/stat.h>
#endif

namespace {

using sentinel::core::ErrorCode;
using sentinel::core::write_file_atomic;

class TempDir {
 public:
  explicit TempDir(const std::string& tag) {
    std::random_device device;
    const auto stamp = std::chrono::high_resolution_clock::now().time_since_epoch().count();
    path_ = std::filesystem::temp_directory_path() / ("sentinel_" + tag + "_" +
                                                      std::to_string(stamp) + "_" +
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

std::vector<std::filesystem::path> entries(const std::filesystem::path& dir) {
  std::vector<std::filesystem::path> out;
  for (const auto& entry : std::filesystem::directory_iterator(dir)) {
    out.push_back(entry.path().filename());
  }
  return out;
}

#ifndef _WIN32
std::filesystem::perms mode_of(const std::filesystem::path& path) {
  struct stat info {};
  EXPECT_EQ(::stat(path.c_str(), &info), 0);
  return static_cast<std::filesystem::perms>(info.st_mode & 0777);
}
#endif

TEST(AtomicFileTest, CreatesReplacesAndRestrictsPermissions) {
  TempDir dir("atomic_file");
  const std::filesystem::path target = dir.path() / "nested" / "config.json";

  auto first = write_file_atomic(target, "first-secret\n", /*owner_only=*/true);
  ASSERT_TRUE(first.ok()) << first.error().describe();
  EXPECT_EQ(read_text(target), "first-secret\n");
  const auto after_first = entries(target.parent_path());
  ASSERT_EQ(after_first.size(), 1U);
  EXPECT_EQ(after_first[0], "config.json");
#ifndef _WIN32
  EXPECT_EQ(mode_of(target), std::filesystem::perms::owner_read |
                                 std::filesystem::perms::owner_write);
  EXPECT_EQ(mode_of(target) & (std::filesystem::perms::group_all |
                               std::filesystem::perms::others_all),
            std::filesystem::perms::none);
#endif

  auto second = write_file_atomic(target, "second-secret\n", /*owner_only=*/true);
  ASSERT_TRUE(second.ok()) << second.error().describe();
  EXPECT_EQ(read_text(target), "second-secret\n");
  EXPECT_EQ(entries(target.parent_path()).size(), 1U);

  auto shared = write_file_atomic(target, "shared\n", /*owner_only=*/false);
  ASSERT_TRUE(shared.ok()) << shared.error().describe();
  EXPECT_EQ(read_text(target), "shared\n");
#ifndef _WIN32
  const auto shared_mode = mode_of(target);
  EXPECT_NE(shared_mode & std::filesystem::perms::owner_read, std::filesystem::perms::none);
  EXPECT_NE(shared_mode & std::filesystem::perms::owner_write, std::filesystem::perms::none);
#endif
}

TEST(AtomicFileTest, ReplaceMovesPreparedTempFileOverTarget) {
  TempDir dir("atomic_replace");
  const std::filesystem::path temp = dir.path() / "prepared";
  const std::filesystem::path target = dir.path() / "final.json";
  ASSERT_TRUE(write_file_atomic(temp, "new-content\n", /*owner_only=*/true).ok());
  ASSERT_TRUE(write_file_atomic(target, "old-content\n", /*owner_only=*/true).ok());

  const auto replaced = sentinel::core::replace_file_atomic(temp, target);
  ASSERT_TRUE(replaced.ok()) << replaced.error().describe();
  EXPECT_EQ(read_text(target), "new-content\n");
  EXPECT_FALSE(std::filesystem::exists(temp));
#ifndef _WIN32
  EXPECT_EQ(mode_of(target), std::filesystem::perms::owner_read |
                                 std::filesystem::perms::owner_write);
#endif

  const auto missing = sentinel::core::replace_file_atomic(dir.path() / "missing", target);
  ASSERT_FALSE(missing.ok());
  EXPECT_EQ(missing.error().code, ErrorCode::io_error);
  EXPECT_EQ(read_text(target), "new-content\n");
}

TEST(AtomicFileTest, FailureLeavesTargetUntouchedAndRemovesTemp) {
  TempDir dir("atomic_file_fail");
  const std::filesystem::path target = dir.path() / "target";
  ASSERT_TRUE(std::filesystem::create_directories(target));

  auto result = write_file_atomic(target, "data\n", /*owner_only=*/true);
  ASSERT_FALSE(result.ok());
  EXPECT_EQ(result.error().code, ErrorCode::io_error);
  EXPECT_TRUE(std::filesystem::is_directory(target));

  // Only the directory remains; no randomized temp files linger.
  const auto remaining = entries(dir.path());
  ASSERT_EQ(remaining.size(), 1U);
  EXPECT_EQ(remaining[0], "target");
}

}  // namespace
