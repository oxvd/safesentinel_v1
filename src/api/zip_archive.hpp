#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#include "core/result.hpp"

namespace sentinel::api {

struct ZipEntry {
  std::string name;
  std::string data;
};

// Minimal ZIP writer (STORE method, no compression) for diagnostics and backup
// archives: UTF-8 names, CRC-32, fixed DOS timestamp (2026-01-01 00:00).
std::string build_zip(const std::vector<ZipEntry>& entries);

// One entry for the streaming file-backed ZIP writer. When `file_path` is
// non-empty, the entry bytes are streamed from disk in bounded chunks instead
// of being held in memory (`data` is ignored).
struct ZipSource {
  std::string name;
  std::string data;
  std::filesystem::path file_path;
};

// Streams a STORE-method ZIP archive to `output_path` using bounded memory
// (64 KiB buffers) even for large file entries. The caller should pass a
// private temporary path and atomically publish it on success. Returns the
// archive size in bytes.
core::Result<std::uint64_t> build_zip_file(const std::filesystem::path& output_path,
                                           const std::vector<ZipSource>& sources);

// Minimal ZIP reader for archives produced by build_zip (STORE method only).
core::Result<std::vector<ZipEntry>> read_zip(std::string_view bytes);

}  // namespace sentinel::api
