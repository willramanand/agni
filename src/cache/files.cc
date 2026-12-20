#include "cache/files.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>

#include "platform/files.h"

#ifdef _WIN32
#include <process.h>

#include <chrono>
#include <thread>
#else
#include <unistd.h>
#endif

namespace crux {

namespace fs = std::filesystem;

namespace cache_internal {
bool atomic_write_file(const fs::path& dir, const std::string& name,
                       std::string_view label, const std::string& content) {
  if (dir.empty()) {
    return false;
  }
  std::error_code ec;
  const fs::path norm = dir.lexically_normal();
  if (!norm.parent_path().empty()) {
    RequireNoLinks(norm.parent_path(), norm.filename(),
                   std::string(label) + " directory");
  }
  if (!fs::exists(norm, ec)) {
    fs::create_directories(norm, ec);
    if (ec) {
      return false;
    }
  }
  RequireNoLinks(norm, name, label);
  const fs::path target = norm / name;
  static std::atomic<uint64_t> write_seq{0};
#ifdef _WIN32
  const unsigned long pid = static_cast<unsigned long>(_getpid());
#else
  const unsigned long pid = static_cast<unsigned long>(::getpid());
#endif
  const fs::path staged = norm / ("." + name + ".tmp-" + std::to_string(pid) +
                                  "-" + std::to_string(++write_seq));
  StageFile(staged, content, target);
  for (int attempt = 0;; ++attempt) {
    fs::rename(staged, target, ec);
    if (!ec) {
      return true;
    }
    if (attempt == 4) {
      break;
    }
#ifdef _WIN32
    std::this_thread::sleep_for(std::chrono::milliseconds(4));
#else
    break;
#endif
  }
  try {
    PublishFile(staged, target);
    return true;
  } catch (const std::exception&) {
    std::error_code ignored;
    fs::remove(staged, ignored);
    return false;
  }
}

}  // namespace cache_internal

using cache_internal::atomic_write_file;

bool write_regular_cache_file(const fs::path& dir, std::string_view name,
                              std::string_view label, std::string_view bytes) {
  try {
    return atomic_write_file(dir, std::string(name), label, std::string(bytes));
  } catch (const std::exception&) {
    return false;
  }
}

std::optional<std::string> read_regular_cache_file(const fs::path& file,
                                                   std::string_view label,
                                                   size_t max_bytes) {
  try {
    if (file.empty()) {
      return std::nullopt;
    }
    const fs::path norm = file.lexically_normal();
    const fs::path parent = norm.parent_path();
    if (!parent.empty()) {
      if (!parent.parent_path().empty() && !parent.filename().empty()) {
        RequireNoLinks(parent.parent_path(),
                       parent.filename() / norm.filename(), label);
      }
      RequireNoLinks(parent, norm.filename(), label);
    }
    const auto read = ReadBounded(file, max_bytes);
    if (read.status != BoundedRead::kOk) {
      return std::nullopt;
    }
    return read.text;
  } catch (const std::exception&) {
    return std::nullopt;
  }
}

}  // namespace crux
