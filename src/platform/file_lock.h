#ifndef AGNI_SRC_PLATFORM_FILE_LOCK_H_
#define AGNI_SRC_PLATFORM_FILE_LOCK_H_

#include <filesystem>

namespace crux {

// Exclusive OS advisory lock (LockFileEx / flock) on a persistent lock file,
// held until destruction; the OS releases it if the process dies. Lock files
// are never deleted. A holder that waits more than about 2 s says so on stderr
// ("waiting for lock <path>").
class FileLock {
 public:
  explicit FileLock(const std::filesystem::path& path);
  ~FileLock();
  FileLock(const FileLock&) = delete;
  FileLock& operator=(const FileLock&) = delete;

 private:
#ifdef _WIN32
  void* handle_ = nullptr;  // HANDLE
#else
  int handle_ = -1;
#endif
};

}  // namespace crux

#endif  // AGNI_SRC_PLATFORM_FILE_LOCK_H_
