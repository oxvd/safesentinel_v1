#include "core/secrets.hpp"

#include <gtest/gtest.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <random>
#include <string>
#include <system_error>

#include "core/crypto.hpp"

namespace {

using sentinel::core::crypto::from_hex;
using sentinel::core::crypto::random_hex;
using sentinel::core::ErrorCode;
using sentinel::core::SecretStore;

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

}  // namespace

TEST(SecretStoreTest, CreatesKeyFileAndPersistsEncryptedSecrets) {
  TempDir dir("secrets");
  auto opened = SecretStore::open(dir.path());
  ASSERT_TRUE(opened.ok()) << opened.error().describe();
  SecretStore store = std::move(opened.value());

  const auto key_file = dir.path() / "secrets.key";
  ASSERT_TRUE(std::filesystem::exists(key_file));
  const std::string key_text = read_text(key_file);
  EXPECT_EQ(key_text.size(), 65U);  // 64 hex chars + newline
  EXPECT_TRUE(from_hex(std::string(key_text.c_str(), 64)).ok());
  EXPECT_FALSE(std::filesystem::exists(dir.path() / "secrets.enc"));

  EXPECT_FALSE(store.get("TELEGRAM_TOKEN").value().has_value());
  ASSERT_TRUE(store.set("TELEGRAM_TOKEN", "secret-value-123").ok());
  ASSERT_TRUE(store.set("WEBHOOK_SECRET", "hook-secret").ok());
  EXPECT_EQ(store.get("TELEGRAM_TOKEN").value(), "secret-value-123");

  const auto names = store.names();
  ASSERT_TRUE(names.ok());
  EXPECT_EQ(names.value(), (std::vector<std::string>{"TELEGRAM_TOKEN", "WEBHOOK_SECRET"}));

  // secrets.enc never contains plaintext values.
  const std::string enc_text = read_text(dir.path() / "secrets.enc");
  EXPECT_EQ(enc_text.find("secret-value-123"), std::string::npos);
  EXPECT_EQ(enc_text.find("hook-secret"), std::string::npos);
  EXPECT_NE(enc_text.find("TELEGRAM_TOKEN"), std::string::npos);

  // Reopening with the same key file decrypts the stored values.
  auto reopened = SecretStore::open(dir.path());
  ASSERT_TRUE(reopened.ok()) << reopened.error().describe();
  EXPECT_EQ(reopened.value().get("TELEGRAM_TOKEN").value(), "secret-value-123");
  EXPECT_EQ(reopened.value().get("WEBHOOK_SECRET").value(), "hook-secret");

  ASSERT_TRUE(reopened.value().erase("TELEGRAM_TOKEN").ok());
  EXPECT_FALSE(reopened.value().get("TELEGRAM_TOKEN").value().has_value());
  ASSERT_TRUE(reopened.value().erase("MISSING").ok());
  auto third = SecretStore::open(dir.path());
  ASSERT_TRUE(third.ok());
  EXPECT_FALSE(third.value().get("TELEGRAM_TOKEN").value().has_value());
  EXPECT_EQ(third.value().get("WEBHOOK_SECRET").value(), "hook-secret");
  EXPECT_EQ(third.value().set("", "x").error().code, ErrorCode::invalid_argument);
}

TEST(SecretStoreTest, AcceptsHexAndBase64MasterKeyOverrides) {
  TempDir dir("secrets_override");
  const std::string hex_zero_key(64, '0');
  const std::string base64_zero_key = "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA=";
  auto created = SecretStore::open(dir.path(), base64_zero_key);
  ASSERT_TRUE(created.ok()) << created.error().describe();
  ASSERT_TRUE(created.value().set("API_KEY", "value-1").ok());
  EXPECT_FALSE(std::filesystem::exists(dir.path() / "secrets.key"));

  // The same 32 zero bytes expressed as hex decrypt the file.
  auto reopened = SecretStore::open(dir.path(), hex_zero_key);
  ASSERT_TRUE(reopened.ok()) << reopened.error().describe();
  EXPECT_EQ(reopened.value().get("API_KEY").value(), "value-1");

  // A different key fails to decrypt with a clear error.
  const auto other_key = random_hex(32);
  ASSERT_TRUE(other_key.ok());
  auto wrong = SecretStore::open(dir.path(), other_key.value());
  ASSERT_FALSE(wrong.ok());
  EXPECT_EQ(wrong.error().code, ErrorCode::crypto_error);

  auto invalid = SecretStore::open(dir.path(), "too-short");
  ASSERT_FALSE(invalid.ok());
  EXPECT_EQ(invalid.error().code, ErrorCode::invalid_argument);
}

TEST(SecretStoreTest, ExternalOnlyModeRequiresMasterKeyOverride) {
  TempDir dir("secrets_external");
  sentinel::core::SecretStoreOptions options;
  options.allow_key_file = false;

  auto missing = SecretStore::open(dir.path(), {}, options);
  ASSERT_FALSE(missing.ok());
  EXPECT_EQ(missing.error().code, ErrorCode::invalid_argument);
  EXPECT_NE(missing.error().message.find("master key required"), std::string::npos);
  EXPECT_FALSE(std::filesystem::exists(dir.path() / "secrets.key"));

  const std::string zero_key(64, '0');
  auto opened = SecretStore::open(dir.path(), zero_key, options);
  ASSERT_TRUE(opened.ok()) << opened.error().describe();
  EXPECT_FALSE(opened.value().key_file_used());
  EXPECT_FALSE(opened.value().key_generated());
  ASSERT_TRUE(opened.value().set("API_KEY", "value-1").ok());
  EXPECT_FALSE(std::filesystem::exists(dir.path() / "secrets.key"));

  auto reopened = SecretStore::open(dir.path(), zero_key, options);
  ASSERT_TRUE(reopened.ok()) << reopened.error().describe();
  EXPECT_EQ(reopened.value().get("API_KEY").value(), "value-1");
}

TEST(SecretStoreTest, ReportsGeneratedAndExistingKeyFile) {
  TempDir dir("secrets_key_flags");
  auto generated = SecretStore::open(dir.path());
  ASSERT_TRUE(generated.ok()) << generated.error().describe();
  EXPECT_TRUE(generated.value().key_generated());
  EXPECT_TRUE(generated.value().key_file_used());
  ASSERT_TRUE(generated.value().set("API_KEY", "value-1").ok());

  auto reopened = SecretStore::open(dir.path());
  ASSERT_TRUE(reopened.ok()) << reopened.error().describe();
  EXPECT_FALSE(reopened.value().key_generated());
  EXPECT_TRUE(reopened.value().key_file_used());

  auto override_key = SecretStore::open(dir.path(), std::string(64, 'a'));
  // The stored secrets were encrypted with the generated key, so a different
  // key cannot decrypt; opening a fresh directory with an override reports
  // no key-file use.
  EXPECT_FALSE(override_key.ok());
  TempDir other("secrets_key_override_flags");
  auto fresh = SecretStore::open(other.path(), std::string(64, 'a'));
  ASSERT_TRUE(fresh.ok()) << fresh.error().describe();
  EXPECT_FALSE(fresh.value().key_generated());
  EXPECT_FALSE(fresh.value().key_file_used());
}

#ifndef _WIN32
TEST(SecretStoreTest, RejectsInsecureKeyFilePermissions) {
  TempDir dir("secrets_insecure_key");
  const std::filesystem::path key_file = dir.path() / "secrets.key";
  {
    std::ofstream stream(key_file, std::ios::binary | std::ios::trunc);
    stream << std::string(64, 'a') << "\n";
  }
  std::filesystem::permissions(key_file,
                               std::filesystem::perms::owner_all |
                                   std::filesystem::perms::group_read |
                                   std::filesystem::perms::others_read,
                               std::filesystem::perm_options::replace);
  auto rejected = SecretStore::open(dir.path());
  ASSERT_FALSE(rejected.ok());
  EXPECT_EQ(rejected.error().code, ErrorCode::io_error);
  EXPECT_NE(rejected.error().message.find("insecure permissions"), std::string::npos);
  EXPECT_NE(rejected.error().message.find("chmod 600"), std::string::npos);

  std::filesystem::permissions(key_file,
                               std::filesystem::perms::owner_read |
                                   std::filesystem::perms::owner_write,
                               std::filesystem::perm_options::replace);
  auto accepted = SecretStore::open(dir.path());
  ASSERT_TRUE(accepted.ok()) << accepted.error().describe();
  EXPECT_TRUE(accepted.value().key_file_used());
}
#endif

TEST(SecretStoreTest, RejectsTamperedOrMalformedFiles) {
  TempDir dir("secrets_tamper");
  auto created = SecretStore::open(dir.path());
  ASSERT_TRUE(created.ok());
  ASSERT_TRUE(created.value().set("KEY", "value").ok());

  // Tamper with the ciphertext (last hex nibble flipped).
  std::string text = read_text(dir.path() / "secrets.enc");
  const auto pos = text.rfind('"');
  ASSERT_NE(pos, std::string::npos);
  const auto value_pos = text.find("ciphertext");
  ASSERT_NE(value_pos, std::string::npos);
  const auto open_quote = text.find('"', text.find(':', value_pos));
  ASSERT_NE(open_quote, std::string::npos);
  ASSERT_NE(open_quote + 1, std::string::npos);
  const char original = text[open_quote + 1];
  text[open_quote + 1] = (original == '0') ? '1' : '0';
  {
    std::ofstream stream(dir.path() / "secrets.enc", std::ios::binary | std::ios::trunc);
    stream << text;
  }
  auto tampered = SecretStore::open(dir.path());
  ASSERT_FALSE(tampered.ok());
  EXPECT_EQ(tampered.error().code, ErrorCode::crypto_error);

  // Malformed JSON.
  {
    std::ofstream stream(dir.path() / "secrets.enc", std::ios::binary | std::ios::trunc);
    stream << "{not json";
  }
  auto malformed = SecretStore::open(dir.path());
  ASSERT_FALSE(malformed.ok());
  EXPECT_EQ(malformed.error().code, ErrorCode::parse_error);
}

TEST(SecretStoreTest, RejectsUnusableSecretPathsWithoutOverwriting) {
  {
    TempDir dir("secrets_bad_key");
    ASSERT_TRUE(std::filesystem::create_directory(dir.path() / "secrets.key"));
    auto opened = SecretStore::open(dir.path());
    ASSERT_FALSE(opened.ok());
    EXPECT_EQ(opened.error().code, ErrorCode::io_error);
    EXPECT_TRUE(std::filesystem::is_directory(dir.path() / "secrets.key"));
  }
  {
    TempDir dir("secrets_bad_enc");
    ASSERT_TRUE(std::filesystem::create_directory(dir.path() / "secrets.enc"));
    auto opened = SecretStore::open(dir.path());
    ASSERT_FALSE(opened.ok());
    EXPECT_EQ(opened.error().code, ErrorCode::io_error);
    EXPECT_TRUE(std::filesystem::is_directory(dir.path() / "secrets.enc"));
  }
  {
    TempDir dir("secrets_empty_enc");
    {
      std::ofstream stream(dir.path() / "secrets.enc", std::ios::binary | std::ios::trunc);
    }
    auto opened = SecretStore::open(dir.path());
    ASSERT_FALSE(opened.ok());
    EXPECT_EQ(opened.error().code, ErrorCode::parse_error);
  }
}
