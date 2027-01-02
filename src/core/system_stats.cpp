#include "core/system_stats.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <mutex>
#include <string>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <psapi.h>
#elif defined(__linux__)
#include <fstream>
#include <sstream>
#include <unistd.h>
#include <vector>
#else
#include <fstream>
#include <sys/resource.h>
#include <sys/time.h>
#include <unistd.h>
#endif

namespace sentinel::core {
namespace {

struct CpuDeltaState {
  std::mutex mutex;
  bool have_previous = false;
  double previous_cpu_100ns = 0.0;
  std::chrono::steady_clock::time_point previous_time{};

  double update(double cpu_100ns, std::chrono::steady_clock::time_point now) {
    if (!std::isfinite(cpu_100ns) || cpu_100ns < 0.0) {
      have_previous = false;
      return 0.0;
    }
    if (!have_previous || cpu_100ns < previous_cpu_100ns) {
      have_previous = true;
      previous_cpu_100ns = cpu_100ns;
      previous_time = now;
      return 0.0;
    }
    const double elapsed_100ns =
        std::chrono::duration<double>(now - previous_time).count() * 10'000'000.0;
    const double delta_cpu = cpu_100ns - previous_cpu_100ns;
    previous_cpu_100ns = cpu_100ns;
    previous_time = now;
    if (elapsed_100ns <= 1.0) {
      return 0.0;
    }
    return std::max(0.0, delta_cpu / elapsed_100ns * 100.0);
  }
};

#ifdef _WIN32
double windows_process_cpu_100ns() {
  FILETIME creation{};
  FILETIME exit_time{};
  FILETIME kernel{};
  FILETIME user{};
  if (!GetProcessTimes(GetCurrentProcess(), &creation, &exit_time, &kernel, &user)) {
    return -1.0;
  }
  const auto as_u64 = [](const FILETIME& value) -> unsigned long long {
    ULARGE_INTEGER combined;
    combined.LowPart = value.dwLowDateTime;
    combined.HighPart = value.dwHighDateTime;
    return combined.QuadPart;
  };
  return static_cast<double>(as_u64(kernel)) + static_cast<double>(as_u64(user));
}
#elif !defined(__linux__)
double posix_process_cpu_100ns() {
  struct rusage usage {};
  if (getrusage(RUSAGE_SELF, &usage) != 0) {
    return -1.0;
  }
  const auto to_100ns = [](const struct timeval& value) {
    return (static_cast<double>(value.tv_sec) * 1'000'000.0 +
            static_cast<double>(value.tv_usec)) *
           10.0;
  };
  return to_100ns(usage.ru_utime) + to_100ns(usage.ru_stime);
}
#endif

}  // namespace

ProcessStats sample_process_stats() {
  ProcessStats stats;
#ifdef _WIN32
  PROCESS_MEMORY_COUNTERS memory{};
  if (GetProcessMemoryInfo(GetCurrentProcess(), &memory, static_cast<DWORD>(sizeof(memory)))) {
    stats.rss_mb = static_cast<double>(memory.WorkingSetSize) / (1024.0 * 1024.0);
  }
  static CpuDeltaState cpu_state;
  std::lock_guard<std::mutex> lock(cpu_state.mutex);
  stats.cpu_percent = cpu_state.update(windows_process_cpu_100ns(), std::chrono::steady_clock::now());
#elif defined(__linux__)
  const long page_size = sysconf(_SC_PAGESIZE);
  std::ifstream statm("/proc/self/statm");
  long long total_pages = 0;
  long long resident_pages = 0;
  if (statm >> total_pages >> resident_pages && resident_pages > 0 && page_size > 0) {
    stats.rss_mb =
        static_cast<double>(resident_pages) * static_cast<double>(page_size) / (1024.0 * 1024.0);
  }
  const long ticks = sysconf(_SC_CLK_TCK);
  std::ifstream stat("/proc/self/stat");
  std::string line;
  if (ticks > 0 && std::getline(stat, line)) {
    const std::size_t close = line.rfind(')');
    if (close != std::string::npos && close + 1 < line.size()) {
      std::istringstream fields_stream(line.substr(close + 1));
      std::vector<std::string> fields;
      std::string token;
      while (fields_stream >> token) {
        fields.push_back(token);
      }
      // Fields after ')' start at field 3 (state); utime=14, stime=15, starttime=22.
      if (fields.size() > 19U) {
        try {
          const double utime = static_cast<double>(std::stoll(fields[11]));
          const double stime = static_cast<double>(std::stoll(fields[12]));
          const double starttime = static_cast<double>(std::stoll(fields[19]));
          double uptime = 0.0;
          std::ifstream uptime_file("/proc/uptime");
          (void)(uptime_file >> uptime);
          const double elapsed = uptime - starttime / static_cast<double>(ticks);
          const double cpu_seconds = (utime + stime) / static_cast<double>(ticks);
          if (elapsed > 0.01 && std::isfinite(cpu_seconds) && cpu_seconds >= 0.0) {
            stats.cpu_percent = std::max(0.0, cpu_seconds / elapsed * 100.0);
          }
        } catch (const std::exception&) {
          // Leave CPU percentage at zero if /proc data is unexpected.
        }
      }
    }
  }
#else
  struct rusage usage {};
  if (getrusage(RUSAGE_SELF, &usage) == 0 && usage.ru_maxrss > 0) {
#if defined(__APPLE__)
    stats.rss_mb = static_cast<double>(usage.ru_maxrss) / (1024.0 * 1024.0);
#else
    stats.rss_mb = static_cast<double>(usage.ru_maxrss) / 1024.0;
#endif
  }
  static CpuDeltaState cpu_state;
  std::lock_guard<std::mutex> lock(cpu_state.mutex);
  stats.cpu_percent = cpu_state.update(posix_process_cpu_100ns(), std::chrono::steady_clock::now());
#endif
  return stats;
}

}  // namespace sentinel::core
