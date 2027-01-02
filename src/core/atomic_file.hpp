#pragma once

#include <filesystem>
#include <string_view>

#include "core/result.hpp"

namespace sentinel::core {

// Atomically replaces final_path with bytes via a randomized temp file in the
// same directory:
//  - the temp file is created exclusively with owner-only permissions before
//    any data is written when owner_only is true (mode 0600 on POSIX,
//    protected owner DACL on Windows);
//  - data is fsync'd before rename, and the parent directory is fsync'd on
//    POSIX (best effort where the filesystem does not support it);
//  - on any failure the temp file is removed and final_path is untouched.
Status write_file_atomic(const std::filesystem::path& final_path, std::string_view bytes,
                         bool owner_only);

// Durably replaces final_path with an already-written temporary file in the
// same directory: flushes the temp file, atomically renames over final_path
// (MoveFileExW REPLACE_EXISTING|WRITE_THROUGH on Windows) and syncs the parent
// directory on POSIX. On failure the temp file is removed and final_path is
// left untouched.
Status replace_file_atomic(const std::filesystem::path& temp_path,
                           const std::filesystem::path& final_path);

}  // namespace sentinel::core
