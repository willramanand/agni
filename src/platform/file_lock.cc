#include "platform/file_lock.h"

#include <chrono>
#include <cstdio>
#include <expected>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <system_error>
#include <thread>
#include <utility>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>  // IWYU pragma: keep
#else
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

#include <cerrno>
#endif

namespace crux {

namespace {
enum class LockAttempt { kLocked, kBusy, kFailed };
// Polls a non-blocking lock for about 2 s, then says on stderr that this
// process is waiting (another build holds the lock) and blocks. Returns false
// if locking fails outright.
template <typename Attempt>
bool Acquire(const std::filesystem::path& path, Attempt attempt) {
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(2);
  while (true) {
    const auto result = attempt(false);
    if (result != LockAttempt::kBusy) {
      return result == LockAttempt::kLocked;
    }
    if (std::chrono::steady_clock::now() >= deadline) {
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  std::fprintf(stderr, "waiting for lock %s\n", path.string().c_str());
  std::fflush(stderr);
  return attempt(true) == LockAttempt::kLocked;
}
}  // namespace
std::expected<FileLock, std::string> FileLock::TryAcquire(
    const std::filesystem::path& path) {
  if (!path.parent_path().empty()) {
    std::error_code error;
    std::filesystem::create_directories(path.parent_path(), error);
    if (error) {
      return std::unexpected("cannot create lock directory " +
                             path.parent_path().string() + ": " +
                             error.message());
    }
  }
#ifdef _WIN32
  // Lock files persist: deleting one would let a waiter lock an unlinked file
  // while a newcomer locks its replacement. Sharing flags keep the file
  // openable by every concurrent build. A link planted at the lock name (it may
  // sit in an untrusted tree's `.agni/build`) is opened itself, never followed:
  // no file is created or opened at its target.
  HANDLE file = CreateFileW(
      path.c_str(), GENERIC_READ | GENERIC_WRITE,
      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
      OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT,
      nullptr);
  if (file == INVALID_HANDLE_VALUE) {
    return std::unexpected("cannot open cache lock " + path.string());
  }
  auto attempt = [&](bool wait) {
    OVERLAPPED region{};
    const DWORD flags =
        LOCKFILE_EXCLUSIVE_LOCK | (wait ? 0 : LOCKFILE_FAIL_IMMEDIATELY);
    if (LockFileEx(file, flags, 0, MAXDWORD, MAXDWORD, &region)) {
      return LockAttempt::kLocked;
    }
    return !wait && GetLastError() == ERROR_LOCK_VIOLATION
               ? LockAttempt::kBusy
               : LockAttempt::kFailed;
  };
  if (!Acquire(path, attempt)) {
    CloseHandle(file);
    return std::unexpected("cannot lock cache " + path.string());
  }
  return FileLock(file);
#else
  int file = -1;
  do {
    // O_NOFOLLOW: a link planted at the lock name fails closed instead of being
    // followed.
    file =
        ::open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0644);
  } while (file < 0 && errno == EINTR);
  if (file < 0) {
    const int open_errno = errno;
    return std::unexpected(
        "cannot open cache lock " + path.string() +
        (open_errno == ELOOP ? " (it is a symbolic link; remove it)" : ""));
  }
  auto attempt = [&](bool wait) {
    int status = 0;
    do {
      status = ::flock(file, LOCK_EX | (wait ? 0 : LOCK_NB));
    } while (status != 0 && errno == EINTR);
    if (status == 0) {
      return LockAttempt::kLocked;
    }
    return !wait && errno == EWOULDBLOCK ? LockAttempt::kBusy
                                         : LockAttempt::kFailed;
  };
  if (!Acquire(path, attempt)) {
    ::close(file);
    return std::unexpected("cannot lock cache " + path.string());
  }
  return FileLock(file);
#endif
}
// Wave R6: remove once callers use Try*
FileLock::FileLock(const std::filesystem::path& path) {
  auto lock = TryAcquire(path);
  if (!lock) {
    throw std::runtime_error(lock.error());
  }
  *this = std::move(*lock);
}
FileLock::FileLock(FileLock&& other) noexcept : handle_(other.handle_) {
#ifdef _WIN32
  other.handle_ = nullptr;
#else
  other.handle_ = -1;
#endif
}
FileLock& FileLock::operator=(FileLock&& other) noexcept {
  if (this == &other) {
    return *this;
  }
#ifdef _WIN32
  if (handle_ != nullptr) {
    OVERLAPPED region{};
    UnlockFileEx(handle_, 0, MAXDWORD, MAXDWORD, &region);
    CloseHandle(handle_);
  }
  handle_ = other.handle_;
  other.handle_ = nullptr;
#else
  if (handle_ >= 0) {
    ::flock(handle_, LOCK_UN);
    ::close(handle_);
  }
  handle_ = other.handle_;
  other.handle_ = -1;
#endif
  return *this;
}
FileLock::~FileLock() {
#ifdef _WIN32
  if (handle_ != nullptr) {
    OVERLAPPED region{};
    UnlockFileEx(handle_, 0, MAXDWORD, MAXDWORD, &region);
    CloseHandle(handle_);
  }
#else
  if (handle_ >= 0) {
    ::flock(handle_, LOCK_UN);
    ::close(handle_);
  }
#endif
}

}  // namespace crux
