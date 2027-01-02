#include "core/env.hpp"

#include <cstdlib>
#include <mutex>
#include <string>

namespace sentinel::core {
namespace {

std::mutex& env_mutex() {
  static std::mutex mutex;
  return mutex;
}

bool valid_env_name(std::string_view name) {
  if (name.empty() || name.size() > 1024U) {
    return false;
  }
  for (const char ch : name) {
    if (ch == '=' || ch == '\0') {
      return false;
    }
  }
  return true;
}

}  // namespace

std::optional<std::string> read_env(std::string_view name) {
  if (!valid_env_name(name)) {
    return std::nullopt;
  }
  const std::string key(name);
  std::lock_guard<std::mutex> lock(env_mutex());
#ifdef _WIN32
  char* value = nullptr;
  std::size_t length = 0;
  if (_dupenv_s(&value, &length, key.c_str()) != 0 || value == nullptr) {
    return std::nullopt;
  }
  std::string result(value);
  std::free(value);
  return result;
#else
  const char* value = std::getenv(key.c_str());
  if (value == nullptr) {
    return std::nullopt;
  }
  return std::string(value);
#endif
}

Status set_env(std::string_view name, std::string_view value) {
  if (!valid_env_name(name)) {
    return Status::error(ErrorCode::invalid_argument, "invalid environment variable name", "env");
  }
  if (value.find('\0') != std::string_view::npos) {
    return Status::error(ErrorCode::invalid_argument, "environment value contains NUL", "env");
  }
  const std::string key(name);
  const std::string stored(value);
  std::lock_guard<std::mutex> lock(env_mutex());
#ifdef _WIN32
  if (_putenv_s(key.c_str(), stored.c_str()) != 0) {
    return Status::error(ErrorCode::io_error, "cannot set environment variable", "env");
  }
#else
  if (setenv(key.c_str(), stored.c_str(), 1) != 0) {
    return Status::error(ErrorCode::io_error, "cannot set environment variable", "env");
  }
#endif
  return Status::success();
}

Status unset_env(std::string_view name) {
  if (!valid_env_name(name)) {
    return Status::error(ErrorCode::invalid_argument, "invalid environment variable name", "env");
  }
  const std::string key(name);
  std::lock_guard<std::mutex> lock(env_mutex());
#ifdef _WIN32
  if (_putenv_s(key.c_str(), "") != 0) {
    return Status::error(ErrorCode::io_error, "cannot unset environment variable", "env");
  }
#else
  if (unsetenv(key.c_str()) != 0) {
    return Status::error(ErrorCode::io_error, "cannot unset environment variable", "env");
  }
#endif
  return Status::success();
}

}  // namespace sentinel::core
