#include "core/env.hpp"

#include <gtest/gtest.h>

#include <atomic>
#include <cstdlib>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace {

void set_test_env(const char* name, const char* value) {
  ASSERT_TRUE(sentinel::core::set_env(name, value).ok());
}

void unset_test_env(const char* name) {
  ASSERT_TRUE(sentinel::core::unset_env(name).ok());
}

class ScopedEnv {
 public:
  ScopedEnv(const char* name, const char* value) : name_(name) {
    if (value != nullptr) {
      set_test_env(name, value);
    } else {
      unset_test_env(name);
    }
  }
  ~ScopedEnv() { unset_test_env(name_); }
  ScopedEnv(const ScopedEnv&) = delete;
  ScopedEnv& operator=(const ScopedEnv&) = delete;

 private:
  const char* name_;
};

}  // namespace

TEST(EnvTest, ReadsSetVariable) {
  ScopedEnv scope("SENTINEL_TEST_ENV_READS", "rtsp://viewer:pass@127.0.0.1/live");
  const auto value = sentinel::core::read_env("SENTINEL_TEST_ENV_READS");
  ASSERT_TRUE(value.has_value());
  EXPECT_EQ(*value, "rtsp://viewer:pass@127.0.0.1/live");
}

TEST(EnvTest, ReturnsNulloptWhenUnset) {
  ScopedEnv scope("SENTINEL_TEST_ENV_UNSET", nullptr);
  EXPECT_FALSE(sentinel::core::read_env("SENTINEL_TEST_ENV_UNSET").has_value());
  EXPECT_FALSE(sentinel::core::read_env("").has_value());
}

TEST(EnvTest, RejectsInvalidNamesAndSupportsConcurrentAccess) {
  EXPECT_EQ(sentinel::core::set_env("", "x").error().code,
            sentinel::core::ErrorCode::invalid_argument);
  EXPECT_EQ(sentinel::core::set_env("BAD=NAME", "x").error().code,
            sentinel::core::ErrorCode::invalid_argument);
  EXPECT_EQ(sentinel::core::read_env("BAD=NAME").has_value(), false);
  ScopedEnv scope("SENTINEL_TEST_ENV_CONCURRENT", "initial");
  std::atomic<bool> stop{false};
  std::thread writer([&] {
    for (int i = 0; i < 2000; ++i) {
      (void)sentinel::core::set_env("SENTINEL_TEST_ENV_CONCURRENT",
                                    i % 2 == 0 ? "value-even" : "value-odd");
    }
    stop.store(true);
  });
  std::thread reader([&] {
    while (!stop.load()) {
      const auto value = sentinel::core::read_env("SENTINEL_TEST_ENV_CONCURRENT");
      if (value.has_value()) {
        EXPECT_TRUE(*value == "initial" || *value == "value-even" || *value == "value-odd");
      }
    }
  });
  writer.join();
  reader.join();
}

TEST(EnvTest, DistinguishesEmptyValueFromUnset) {
  ScopedEnv scope("SENTINEL_TEST_ENV_EMPTY", "");
  const auto value = sentinel::core::read_env("SENTINEL_TEST_ENV_EMPTY");
#ifdef _WIN32
  // _putenv_s(name, "") removes the variable on Windows.
  EXPECT_FALSE(value.has_value());
#else
  ASSERT_TRUE(value.has_value());
  EXPECT_TRUE(value->empty());
#endif
}
