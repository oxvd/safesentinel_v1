#pragma once

#include <optional>
#include <string>
#include <string_view>

#include "core/result.hpp"

namespace sentinel::core {

// Returns the value of the environment variable `name`, or std::nullopt when
// the variable is unset. An empty value is returned as an empty string.
// Windows-safe (_dupenv_s) so strict MSVC warning builds stay clean.
// Uses a process-wide mutex shared with set_env/unset_env; external libc
// setenv/putenv calls should happen before worker threads start.
std::optional<std::string> read_env(std::string_view name);

// Sets or unsets an environment variable through the synchronized wrapper.
// Names must be non-empty, contain no '=' or NUL and at most 1024 chars.
Status set_env(std::string_view name, std::string_view value);
Status unset_env(std::string_view name);

}  // namespace sentinel::core
