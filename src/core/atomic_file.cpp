#include "core/atomic_file.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <string>
#include <system_error>

#include "core/crypto.hpp"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <sddl.h>
#else
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace sentinel::core {
namespace {

std::string random_suffix() {
  const auto hex = crypto::random_hex(8);
  if (hex) {
    return hex.value();
  }
  static std::atomic<std::uint64_t> counter{0};
  const auto ticks = static_cast<unsigned long long>(
      std::chrono::steady_clock::now().time_since_epoch().count());
  return std::to_string(ticks) + "_" + std::to_string(counter.fetch_add(1));
}

#ifdef _WIN32
Status restrict_owner_dacl(const std::filesystem::path& path) {
  // Protected DACL granting full control to the owner only (OW = Owner
  // Rights SID); inherited ACEs are removed by the "P" flag.
  PSECURITY_DESCRIPTOR descriptor = nullptr;
  if (ConvertStringSecurityDescriptorToSecurityDescriptorW(L"D:P(A;;FA;;;OW)",
                                                           SDDL_REVISION_1, &descriptor,
                                                           nullptr) == 0) {
    return Status::error(ErrorCode::io_error,
                         "cannot build owner-only security descriptor for '" + path.string() +
                             "'",
                         "atomic_file");
  }
  const BOOL applied = SetFileSecurityW(path.c_str(), DACL_SECURITY_INFORMATION, descriptor);
  LocalFree(descriptor);
  if (applied == 0) {
    return Status::error(ErrorCode::io_error,
                         "cannot restrict permissions on '" + path.string() + "'",
                         "atomic_file");
  }
  return Status::success();
}
#else
Status fsync_directory(const std::filesystem::path& parent) {
  const int dir_fd = ::open(parent.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (dir_fd < 0) {
    return Status::success();  // Best effort (some platforms reject directory open).
  }
  const int rc = ::fsync(dir_fd);
  const int saved = errno;
  ::close(dir_fd);
  if (rc != 0 && saved != EINVAL && saved != ENOTSUP && saved != EROFS) {
    return Status::error(ErrorCode::io_error,
                         "cannot fsync directory '" + parent.string() + "': " +
                             std::strerror(saved),
                         "atomic_file");
  }
  return Status::success();
}
#endif

}  // namespace

Status write_file_atomic(const std::filesystem::path& final_path, std::string_view bytes,
                         bool owner_only) {
  std::error_code ec;
  const std::filesystem::path parent = final_path.parent_path();
  if (!parent.empty()) {
    std::filesystem::create_directories(parent, ec);
    if (ec) {
      return Status::error(ErrorCode::io_error,
                           "cannot create directory '" + parent.string() + "': " + ec.message(),
                           "atomic_file");
    }
  }

  const std::string file_name =
      final_path.filename().empty() ? std::string("file") : final_path.filename().string();

  for (int attempt = 0; attempt < 8; ++attempt) {
    std::filesystem::path temp_path = final_path.parent_path();
    temp_path /= ("." + file_name + ".tmp." + random_suffix());

#ifdef _WIN32
    HANDLE handle = CreateFileW(temp_path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                                FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
      if (GetLastError() == ERROR_FILE_EXISTS) {
        continue;
      }
      return Status::error(ErrorCode::io_error,
                           "cannot create temporary file '" + temp_path.string() + "'",
                           "atomic_file");
    }
    bool write_ok = true;
    std::size_t offset = 0;
    while (offset < bytes.size()) {
      const DWORD chunk = static_cast<DWORD>(
          std::min<std::size_t>(bytes.size() - offset, 1024U * 1024U));
      DWORD written = 0;
      if (WriteFile(handle, bytes.data() + offset, chunk, &written, nullptr) == 0 ||
          written == 0) {
        write_ok = false;
        break;
      }
      offset += written;
    }
    if (write_ok && FlushFileBuffers(handle) == 0) {
      write_ok = false;
    }
    if (CloseHandle(handle) == 0) {
      write_ok = false;
    }
    if (!write_ok) {
      DeleteFileW(temp_path.c_str());
      return Status::error(ErrorCode::io_error,
                           "cannot write temporary file '" + temp_path.string() + "'",
                           "atomic_file");
    }
    if (owner_only) {
      const Status restricted = restrict_owner_dacl(temp_path);
      if (!restricted) {
        DeleteFileW(temp_path.c_str());
        return Status::error(restricted.error().code, restricted.error().message,
                             restricted.error().context);
      }
    }
    if (MoveFileExW(temp_path.c_str(), final_path.c_str(),
                    MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) == 0) {
      DeleteFileW(temp_path.c_str());
      return Status::error(ErrorCode::io_error,
                           "cannot replace '" + final_path.string() + "'", "atomic_file");
    }
    return Status::success();
#else
    const mode_t mode = owner_only ? static_cast<mode_t>(0600) : static_cast<mode_t>(0644);
    const int fd = ::open(temp_path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, mode);
    if (fd < 0) {
      if (errno == EEXIST) {
        continue;
      }
      return Status::error(ErrorCode::io_error,
                           "cannot create temporary file '" + temp_path.string() + "': " +
                               std::strerror(errno),
                           "atomic_file");
    }
    bool write_ok = true;
    int failure_errno = 0;
    if (owner_only && ::fchmod(fd, 0600) != 0) {
      write_ok = false;
      failure_errno = errno;
    }
    std::size_t offset = 0;
    while (write_ok && offset < bytes.size()) {
      const ssize_t written = ::write(fd, bytes.data() + offset, bytes.size() - offset);
      if (written < 0) {
        if (errno == EINTR) {
          continue;
        }
        write_ok = false;
        failure_errno = errno;
        break;
      }
      offset += static_cast<std::size_t>(written);
    }
    if (write_ok && ::fsync(fd) != 0) {
      write_ok = false;
      failure_errno = errno;
    }
    if (::close(fd) != 0 && write_ok) {
      write_ok = false;
      failure_errno = errno;
    }
    if (!write_ok) {
      ::unlink(temp_path.c_str());
      return Status::error(ErrorCode::io_error,
                           "cannot write temporary file '" + temp_path.string() + "': " +
                               std::strerror(failure_errno == 0 ? EIO : failure_errno),
                           "atomic_file");
    }
    if (::rename(temp_path.c_str(), final_path.c_str()) != 0) {
      const int saved = errno;
      ::unlink(temp_path.c_str());
      return Status::error(ErrorCode::io_error,
                           "cannot replace '" + final_path.string() + "': " +
                               std::strerror(saved),
                           "atomic_file");
    }
    if (!parent.empty()) {
      (void)fsync_directory(parent);
    }
    return Status::success();
#endif
  }
  return Status::error(ErrorCode::io_error,
                       "cannot allocate a unique temporary file for '" + final_path.string() + "'",
                       "atomic_file");
}

Status replace_file_atomic(const std::filesystem::path& temp_path,
                           const std::filesystem::path& final_path) {
  if (temp_path.empty() || final_path.empty()) {
    return Status::error(ErrorCode::invalid_argument,
                         "replace_file_atomic requires non-empty paths", "atomic_file");
  }
#ifdef _WIN32
  HANDLE handle = CreateFileW(temp_path.c_str(), GENERIC_WRITE,
                              FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                              FILE_ATTRIBUTE_NORMAL, nullptr);
  if (handle == INVALID_HANDLE_VALUE) {
    return Status::error(ErrorCode::io_error,
                         "cannot open temporary file '" + temp_path.string() + "'",
                         "atomic_file");
  }
  const BOOL flushed = FlushFileBuffers(handle);
  CloseHandle(handle);
  if (flushed == 0) {
    DeleteFileW(temp_path.c_str());
    return Status::error(ErrorCode::io_error,
                         "cannot flush temporary file '" + temp_path.string() + "'",
                         "atomic_file");
  }
  if (MoveFileExW(temp_path.c_str(), final_path.c_str(),
                  MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) == 0) {
    DeleteFileW(temp_path.c_str());
    return Status::error(ErrorCode::io_error,
                         "cannot replace '" + final_path.string() + "'", "atomic_file");
  }
  return Status::success();
#else
  const int fd = ::open(temp_path.c_str(), O_RDONLY | O_CLOEXEC);
  if (fd < 0) {
    return Status::error(ErrorCode::io_error,
                         "cannot open temporary file '" + temp_path.string() + "': " +
                             std::strerror(errno),
                         "atomic_file");
  }
  const int sync_rc = ::fsync(fd);
  const int sync_errno = errno;
  ::close(fd);
  if (sync_rc != 0) {
    ::unlink(temp_path.c_str());
    return Status::error(ErrorCode::io_error,
                         "cannot flush temporary file '" + temp_path.string() + "': " +
                             std::strerror(sync_errno),
                         "atomic_file");
  }
  if (::rename(temp_path.c_str(), final_path.c_str()) != 0) {
    const int saved = errno;
    ::unlink(temp_path.c_str());
    return Status::error(ErrorCode::io_error,
                         "cannot replace '" + final_path.string() + "': " +
                             std::strerror(saved),
                         "atomic_file");
  }
  const std::filesystem::path parent = final_path.parent_path();
  if (!parent.empty()) {
    (void)fsync_directory(parent);
  }
  return Status::success();
#endif
}

}  // namespace sentinel::core
