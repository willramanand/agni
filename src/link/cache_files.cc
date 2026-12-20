#include "link/cache_files.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <string>
#include <system_error>

#include "platform/files.h"

#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif

namespace crux {
namespace fs = std::filesystem;

namespace link_internal {
std::string BundleUniqueSuffix() {
  static std::atomic<std::uint64_t> counter{0};
#ifdef _WIN32
  const auto pid = static_cast<unsigned long long>(_getpid());
#else
  const auto pid = static_cast<unsigned long long>(::getpid());
#endif
  const auto now = std::chrono::steady_clock::now().time_since_epoch().count();
  const auto seq = counter.fetch_add(1, std::memory_order_relaxed);
  return std::to_string(pid) + "-" + std::to_string(now) + "-" +
         std::to_string(seq);
}

bool PublishBundleBestEffort(const fs::path& staged, const fs::path& dest) {
  try {
    PublishFile(staged, dest);
    return true;
  } catch (const std::exception&) {
    std::error_code ec;
    fs::remove(staged, ec);
    return false;
  }
}
}  // namespace link_internal

}  // namespace crux
