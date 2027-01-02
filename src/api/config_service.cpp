#include "api/config_service.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#include <nlohmann/json.hpp>

#include "core/atomic_file.hpp"
#include "core/config.hpp"
#include "core/redact.hpp"
#include "core/time.hpp"

namespace sentinel::api {
namespace {

using core::Error;
using core::ErrorCode;
using core::Status;
using nlohmann::json;
using nlohmann::ordered_json;

bool read_text_file(const std::filesystem::path& path, std::string& out) {
  std::error_code ec;
  if (!std::filesystem::is_regular_file(path, ec) || ec) {
    return false;
  }
  std::ifstream stream(path, std::ios::binary);
  if (!stream) {
    return false;
  }
  out.assign(std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>());
  return true;
}

}  // namespace

ConfigService::ConfigService(store::ConfigRepo& repo, Options options)
    : repo_(&repo), options_(std::move(options)) {
  now_ms_ = options_.now_utc_ms ? options_.now_utc_ms : [] { return core::utc_now_ms(); };
}

std::int64_t ConfigService::now_ms() const { return now_ms_(); }

std::filesystem::path ConfigService::history_file(int version) const {
  return options_.data_dir / "configs" / "history" / ("v" + std::to_string(version) + ".json");
}

nlohmann::json ConfigService::redact_copy(const nlohmann::json& document) {
  return core::redact::json_copy(document);
}

nlohmann::json ConfigService::restore_redacted_secrets(const nlohmann::json& candidate,
                                                       const nlohmann::json& current) {
  const std::string_view marker = core::redact::kMarker;
  if (candidate.is_object() && current.is_object()) {
    nlohmann::json out = candidate;
    for (auto it = out.begin(); it != out.end(); ++it) {
      const auto current_it = current.find(it.key());
      const bool sensitive = core::redact::is_sensitive_key(it.key());
      if (sensitive && it.value().is_string() &&
          std::string_view(it.value().get_ref<const std::string&>()) == marker) {
        if (current_it != current.end() &&
            !(current_it->is_string() &&
              std::string_view(current_it->get_ref<const std::string&>()) == marker)) {
          it.value() = *current_it;
        }
        continue;
      }
      if (current_it != current.end()) {
        it.value() = restore_redacted_secrets(it.value(), *current_it);
      }
    }
    return out;
  }
  if (candidate.is_array() && current.is_array() && candidate.size() == current.size()) {
    nlohmann::json out = candidate;
    for (std::size_t i = 0; i < out.size(); ++i) {
      out[i] = restore_redacted_secrets(out[i], current[i]);
    }
    return out;
  }
  if (candidate.is_string() && current.is_string()) {
    if (candidate.get_ref<const std::string&>().find(core::redact::kMarker) !=
        std::string::npos) {
      return current;
    }
  }
  return candidate;
}

core::Result<int> ConfigService::initialize(const nlohmann::json& initial_document) {
  std::lock_guard<std::mutex> lock(mutex_);
  current_document_ = initial_document;
  current_redacted_ = redact_copy(initial_document);
  const std::string now_utc = core::format_utc_ms(now_ms());

  const Status active_written =
      core::write_file_atomic(options_.data_dir / "configs" / "active.json",
                              current_redacted_.dump(2) + "\n", /*owner_only=*/true);
  if (!active_written) {
    return active_written.error();
  }

  const auto latest = repo_->latest_version();
  if (!latest) {
    return latest.error();
  }
  if (latest.value() == 0) {
    version_ = 1;
    const Status snapshot = core::write_file_atomic(
        history_file(version_), current_document_.dump(2) + "\n", /*owner_only=*/true);
    if (!snapshot) {
      return snapshot.error();
    }
    store::ConfigVersionRecord record;
    record.version = version_;
    record.applied_at_utc = now_utc;
    record.actor = "system";
    record.source = "file";
    record.config_json = current_redacted_.dump();
    record.note = "initial configuration from file";
    auto transaction = repo_->begin_transaction();
    if (!transaction) {
      return transaction.error();
    }
    Status persist = repo_->insert_history(record);
    if (persist) {
      persist = repo_->set_setting("config_version", std::to_string(version_), now_utc);
    }
    if (persist) {
      persist = transaction.value().commit();
    }
    if (!persist) {
      if (transaction.value().active()) {
        (void)transaction.value().rollback();
      }
      std::error_code ignored;
      std::filesystem::remove(history_file(version_), ignored);
      return persist.error();
    }
  } else {
    version_ = latest.value();
  }
  return version_;
}

int ConfigService::version() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return version_;
}

nlohmann::json ConfigService::effective_document() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return current_document_;
}

nlohmann::json ConfigService::effective_redacted() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return current_redacted_;
}

std::string ConfigService::export_redacted_text() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return current_redacted_.dump(2) + "\n";
}

core::Result<nlohmann::ordered_json> ConfigService::validate(
    const nlohmann::json& document) const {
  try {
    core::config::ValidationReport report = core::config::validate(document);
    if (report.ok() && options_.validate_fn) {
      const Status extra = options_.validate_fn(document);
      if (!extra) {
        report.add_error("", std::string(core::to_string(extra.error().code)),
                         extra.error().message);
      }
    }
    return core::config::report_to_json(report);
  } catch (const std::exception& error) {
    core::config::ValidationReport report;
    report.add_error("", "internal_error", error.what());
    return core::config::report_to_json(report);
  }
}

std::optional<nlohmann::json> ConfigService::draft() const {
  std::lock_guard<std::mutex> lock(mutex_);
  std::string text;
  if (!read_text_file(options_.data_dir / "configs" / "draft.json", text) || text.empty()) {
    return std::nullopt;
  }
  const auto parsed = core::config::parse_json(text, "draft.json");
  if (!parsed) {
    return std::nullopt;
  }
  return parsed.value();
}

core::Status ConfigService::save_draft(const nlohmann::json& document) {
  std::lock_guard<std::mutex> lock(mutex_);
  const nlohmann::json restored = restore_redacted_secrets(document, current_document_);
  return core::write_file_atomic(options_.data_dir / "configs" / "draft.json",
                                 restored.dump(2) + "\n", /*owner_only=*/true);
}

core::Status ConfigService::clear_draft() {
  std::lock_guard<std::mutex> lock(mutex_);
  std::error_code ec;
  std::filesystem::remove(options_.data_dir / "configs" / "draft.json", ec);
  return Status::success();
}

ConfigApplyResult ConfigService::apply(const nlohmann::json& document, std::string_view actor,
                                       std::string_view source, std::string_view note) {
  std::lock_guard<std::mutex> lock(mutex_);
  return apply_locked(document, actor, source, note);
}

ConfigApplyResult ConfigService::import_config(const nlohmann::json& document,
                                               std::string_view actor) {
  std::lock_guard<std::mutex> lock(mutex_);
  return apply_locked(document, actor, "import", {});
}

ConfigApplyResult ConfigService::apply_locked(const nlohmann::json& candidate,
                                              std::string_view actor, std::string_view source,
                                              std::string_view note) {
  ConfigApplyResult result;
  result.source = std::string(source);
  const nlohmann::json restored = restore_redacted_secrets(candidate, current_document_);

  const auto report = validate(restored);
  if (!report) {
    result.error_code = report.error().code;
    result.error = report.error().describe();
    return result;
  }
  if (!report.value().at("ok").get<bool>()) {
    result.error_code = ErrorCode::validation_error;
    result.error = "configuration validation failed";
    result.report = report.value();
    return result;
  }

  // Hot reload first: on failure the running runtime must stay untouched.
  if (options_.apply_fn) {
    const Status applied = options_.apply_fn(restored);
    if (!applied) {
      result.error_code = applied.error().code;
      result.error = applied.error().describe();
      return result;
    }
  }

  const nlohmann::json previous_document = current_document_;
  const nlohmann::json previous_redacted = current_redacted_;
  const int previous_version = version_;
  const nlohmann::json redacted = redact_copy(restored);
  const std::string now_utc = core::format_utc_ms(now_ms());
  int latest = version_;
  if (const auto repo_latest = repo_->latest_version(); repo_latest) {
    latest = std::max(latest, repo_latest.value());
  }
  const int new_version = latest + 1;

  struct FileSnapshot {
    std::filesystem::path path;
    bool existed = false;
    bool owner_only = true;
    std::string bytes;
  };
  const auto capture = [](const std::filesystem::path& path, bool owner_only) {
    FileSnapshot snapshot;
    snapshot.path = path;
    snapshot.owner_only = owner_only;
    std::error_code ec;
    snapshot.existed = std::filesystem::exists(path, ec) && !ec;
    if (snapshot.existed) {
      (void)read_text_file(path, snapshot.bytes);
    }
    return snapshot;
  };
  const std::filesystem::path active_path = options_.data_dir / "configs" / "active.json";
  const std::filesystem::path snapshot_path = history_file(new_version);
  const FileSnapshot previous_config = capture(options_.config_path, true);
  const FileSnapshot previous_active = capture(active_path, true);
  const FileSnapshot previous_history = capture(snapshot_path, true);

  const auto restore_snapshot = [](const FileSnapshot& snapshot) {
    std::error_code ec;
    if (snapshot.existed) {
      (void)core::write_file_atomic(snapshot.path, snapshot.bytes, snapshot.owner_only);
    } else {
      std::filesystem::remove(snapshot.path, ec);
    }
  };
  const auto restore_files = [&]() {
    restore_snapshot(previous_history);
    restore_snapshot(previous_active);
    restore_snapshot(previous_config);
  };

  const auto fail_persist = [&](const Status& failure) {
    restore_files();
    current_document_ = previous_document;
    current_redacted_ = previous_redacted;
    version_ = previous_version;
    std::string error_message = failure.error().message;
    if (options_.apply_fn && !previous_document.is_null()) {
      const Status reverted = options_.apply_fn(previous_document);
      if (!reverted) {
        error_message += "; runtime revert failed: " + reverted.error().message;
      }
    }
    result.ok = false;
    result.error_code = failure.error().code;
    result.error = std::move(error_message);
    return result;
  };

  auto transaction = repo_->begin_transaction();
  if (!transaction) {
    return fail_persist(Status::error(transaction.error().code, transaction.error().message,
                                      transaction.error().context));
  }
  Status failure = Status::success();
  if (failure) {
    failure = core::write_file_atomic(options_.config_path, restored.dump(2) + "\n",
                                      /*owner_only=*/true);
  }
  if (failure) {
    failure = core::write_file_atomic(active_path, redacted.dump(2) + "\n",
                                      /*owner_only=*/true);
  }
  if (failure) {
    failure = core::write_file_atomic(snapshot_path, restored.dump(2) + "\n",
                                      /*owner_only=*/true);
  }

  store::ConfigVersionRecord record;
  record.version = new_version;
  record.applied_at_utc = now_utc;
  record.actor = std::string(actor.empty() ? "unknown" : actor);
  record.source = std::string(source.empty() ? "ui" : source);
  record.config_json = redacted.dump();
  if (!note.empty()) {
    record.note = std::string(note);
  }
  if (failure) {
    failure = repo_->insert_history(record);
  }
  if (failure) {
    failure = repo_->set_setting("config_version", std::to_string(new_version), now_utc);
  }
  if (failure) {
    failure = transaction.value().commit();
  }
  if (!failure) {
    if (transaction.value().active()) {
      (void)transaction.value().rollback();
    }
    return fail_persist(failure);
  }

  current_document_ = restored;
  current_redacted_ = redacted;
  version_ = new_version;
  std::error_code ignored;
  std::filesystem::remove(options_.data_dir / "configs" / "draft.json", ignored);

  result.ok = true;
  result.version = new_version;
  result.error_code = ErrorCode::ok;
  return result;
}

ConfigApplyResult ConfigService::rollback(int target_version, std::string_view actor) {
  std::lock_guard<std::mutex> lock(mutex_);
  ConfigApplyResult result;
  result.source = "rollback";
  std::optional<nlohmann::json> target_document;

  // Prefer the unredacted version snapshot file; fall back to the redacted
  // history payload (secrets are restored from the current config).
  std::string text;
  if (read_text_file(history_file(target_version), text) && !text.empty()) {
    const auto parsed = core::config::parse_json(text, "history snapshot");
    if (parsed) {
      target_document = parsed.value();
    }
  }
  if (!target_document.has_value()) {
    const auto record = repo_->get_history(target_version);
    if (!record) {
      result.error_code = record.error().code;
      result.error = record.error().describe();
      return result;
    }
    if (!record.value().has_value()) {
      result.error_code = ErrorCode::not_found;
      result.error = "configuration version " + std::to_string(target_version) + " not found";
      return result;
    }
    const auto parsed = core::config::parse_json(record.value()->config_json, "stored configuration");
    if (!parsed) {
      result.error_code = ErrorCode::parse_error;
      result.error = std::string("stored configuration is not valid JSON: ") +
                     parsed.error().message;
      return result;
    }
    target_document = parsed.value();
  }
  return apply_locked(*target_document, actor, "rollback",
                      "rollback to version " + std::to_string(target_version));
}

core::Result<std::vector<store::ConfigVersionRecord>> ConfigService::history(
    std::size_t limit) const {
  return repo_->list_history(limit);
}

}  // namespace sentinel::api
