#ifndef AGNI_SRC_PLATFORM_FILE_LOCK_H_
#define AGNI_SRC_PLATFORM_FILE_LOCK_H_

#include <expected>
#include <filesystem>
#include <string>

namespace crux {

// Exclusive OS advisory lock (LockFileEx / flock) on a persistent lock file,
// held until destruction; the OS releases it if the process dies. Lock files
// are never deleted. A holder that waits more than about 2 s says so on stderr
// ("waiting for lock <path>").
class FileLock {
 public:
  [[nodiscard]] static std::expected<FileLock, std::string> TryAcquire(
      const std::filesystem::path& path);
  // Wave R6: remove once callers use Try*
  explicit FileLock(const std::filesystem::path& path);
  ~FileLock();
  FileLock(const FileLock&) = delete;
  FileLock& operator=(const FileLock&) = delete;
  FileLock(FileLock&& other) noexcept;
  FileLock& operator=(FileLock&& other) noexcept;

 private:
#ifdef _WIN32
  explicit FileLock(void* handle) noexcept : handle_(handle) {}
  void* handle_ = nullptr;  // HANDLE
#else
  explicit FileLock(int handle) noexcept : handle_(handle) {}
  int handle_ = -1;
#endif
};

}  // namespace crux

#endif  // AGNI_SRC_PLATFORM_FILE_LOCK_H_
