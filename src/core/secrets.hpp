#pragma once

#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "core/crypto.hpp"
#include "core/result.hpp"

namespace sentinel::core {

// Encrypted secret store (Section 11.4): secrets.enc holds a JSON map of
// secret name -> value encrypted with AES-256-GCM (one nonce per secret) using
// a 32-byte master key from SENTINEL_MASTER_KEY (64 hex chars or base64) or a
// secrets.key file (hex, 0600 best effort) generated on first use.
//
struct SecretStoreOptions {
  // When false, SecretStore::open() requires master_key_override and never
  // reads or creates secrets.key (production deployments should supply the
  // master key from SENTINEL_MASTER_KEY / an OS keystore / TPM).
  bool allow_key_file = true;
};

// Lookup order for referenced environment names is: process environment >
// encrypted secrets.enc (Runtime wires SecretStore into its env lookup).
class SecretStore {
 public:
  static Result<SecretStore> open(const std::filesystem::path& data_dir,
                                  const std::string& master_key_override = {},
                                  const SecretStoreOptions& options = {});

  Result<std::optional<std::string>> get(std::string_view name) const;
  Status set(std::string_view name, std::string_view value);
  Status erase(std::string_view name);
  Result<std::vector<std::string>> names() const;

  [[nodiscard]] const std::filesystem::path& file_path() const noexcept { return file_path_; }
  // True when this open() generated a new local secrets.key file.
  [[nodiscard]] bool key_generated() const noexcept { return key_generated_; }
  // True when the master key was read from or written to secrets.key rather
  // than supplied via master_key_override.
  [[nodiscard]] bool key_file_used() const noexcept { return key_file_used_; }

 private:
  SecretStore() = default;

  Status persist() const;

  mutable std::unique_ptr<std::mutex> mutex_ = std::make_unique<std::mutex>();
  std::filesystem::path file_path_;
  crypto::AesGcmKey key_{};
  std::map<std::string, std::string> values_;
  bool key_generated_ = false;
  bool key_file_used_ = false;
};

}  // namespace sentinel::core
