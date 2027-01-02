#pragma once

#include <string>
#include <string_view>

#include <nlohmann/json.hpp>

namespace sentinel::core {

// Recursively merges `overrides` into `base` using JSON-object merge
// semantics: nested objects merge key-by-key, while arrays/scalars replace the
// base value. Used for per-camera runtime_overrides so a camera can override a
// single threshold/FPS/size-filter field without restating the whole runtime
// section.
inline nlohmann::json merge_override_objects(const nlohmann::json& base,
                                             const nlohmann::json& overrides) {
  if (!base.is_object() || !overrides.is_object()) {
    return overrides;
  }
  nlohmann::json merged = base;
  for (auto it = overrides.begin(); it != overrides.end(); ++it) {
    const auto existing = merged.find(it.key());
    if (existing != merged.end() && existing->is_object() && it.value().is_object()) {
      *existing = merge_override_objects(*existing, it.value());
    } else {
      merged[it.key()] = it.value();
    }
  }
  return merged;
}

// Returns runtime[key] deep-merged with overrides[key] when both are objects.
// Missing sections yield an empty object; non-object values are ignored
// (schema validation rejects malformed types before this helper is used).
inline nlohmann::json effective_override_section(const nlohmann::json& runtime,
                                                 const nlohmann::json* overrides,
                                                 std::string_view key) {
  const std::string key_text(key);
  nlohmann::json base = nlohmann::json::object();
  if (runtime.is_object()) {
    const auto it = runtime.find(key_text);
    if (it != runtime.end() && it->is_object()) {
      base = *it;
    }
  }
  if (overrides != nullptr && overrides->is_object()) {
    const auto it = overrides->find(key_text);
    if (it != overrides->end() && it->is_object()) {
      return merge_override_objects(base, *it);
    }
  }
  return base;
}

}  // namespace sentinel::core
