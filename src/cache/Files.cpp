#include "cache/Files.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>

#include "platform/Files.hpp"

#ifdef _WIN32
#include <process.h>

#include <chrono>
#include <thread>
#else
#include <unistd.h>
#endif

namespace Agni {

namespace fs = std::filesystem;

namespace cache_internal {
bool AtomicWriteFile(const fs::path& dir, const std::string& name,
                     std::string_view label, const std::string& content) {
  if (dir.empty()) {
    return false;
  }
  std::error_code ec;
  const fs::path norm = dir.lexically_normal();
  if (!norm.parent_path().empty()) {
    if (!TryRequireNoLinks(norm.parent_path(), norm.filename(),
                           std::string(label) + " directory")) {
      return false;
    }
  }
  if (!fs::exists(norm, ec)) {
    fs::create_directories(norm, ec);
    if (ec) {
      return false;
    }
  }
  if (!TryRequireNoLinks(norm, name, label)) {
    return false;
  }
  const fs::path target = norm / name;
  static std::atomic<uint64_t> write_seq{0};
#ifdef _WIN32
  const unsigned long pid = static_cast<unsigned long>(_getpid());
#else
  const unsigned long pid = static_cast<unsigned long>(::getpid());
#endif
  const fs::path staged = norm / ("." + name + ".tmp-" + std::to_string(pid) +
                                  "-" + std::to_string(++write_seq));
  if (!TryStageFile(staged, content, target)) {
    return false;
  }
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
  if (!TryPublishFile(staged, target)) {
    std::error_code ignored;
    fs::remove(staged, ignored);
    return false;
  }
  return true;
}

}  // namespace cache_internal

using cache_internal::AtomicWriteFile;

bool WriteRegularCacheFile(const fs::path& dir, std::string_view name,
                           std::string_view label, std::string_view bytes) {
  return AtomicWriteFile(dir, std::string(name), label, std::string(bytes));
}

std::optional<std::string> ReadRegularCacheFile(const fs::path& file,
                                                std::string_view label,
                                                size_t max_bytes) {
  if (file.empty()) {
    return std::nullopt;
  }
  const fs::path norm = file.lexically_normal();
  const fs::path parent = norm.parent_path();
  if (!parent.empty()) {
    if (!parent.parent_path().empty() && !parent.filename().empty()) {
      if (!TryRequireNoLinks(parent.parent_path(),
                             parent.filename() / norm.filename(), label)) {
        return std::nullopt;
      }
    }
    if (!TryRequireNoLinks(parent, norm.filename(), label)) {
      return std::nullopt;
    }
  }
  const auto read = ReadBounded(file, max_bytes);
  if (read.m_Status != BoundedRead::Status::Ok) {
    return std::nullopt;
  }
  return read.m_Text;
}

}  // namespace Agni
