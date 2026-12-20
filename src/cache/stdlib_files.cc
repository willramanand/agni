#include "cache/stdlib_files.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <optional>
#include <string>
#include <system_error>

#include "base/digest.h"
#include "hash.hpp"
#include "platform/files.h"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <process.h>
#include <windows.h>  // IWYU pragma: keep

// The SDK time declarations require the types in windows.h first.
#include <sysinfoapi.h>

#include <chrono>
#include <memory>
#include <thread>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#endif

namespace crux::stdlib_internal {

namespace fs = std::filesystem;

std::string unique_temp_suffix() {
  static std::atomic<uint64_t> counter{0};
#ifdef _WIN32
  const auto pid = static_cast<unsigned long long>(_getpid());
#else
  const auto pid = static_cast<unsigned long long>(::getpid());
#endif
  return std::to_string(pid) + "-" + std::to_string(++counter);
}

std::optional<DualHash> stream_regular_file(const fs::path& file,
                                            uint64_t limit,
                                            const Digest* product_secret,
                                            const fs::path* copy_to,
                                            uint64_t* bytes_streamed) {
  Hasher raw;
  std::optional<Hasher> prod;
  if (product_secret) {
    prod.emplace(*product_secret);
    prod->update("crux-file-1\n");
  }
#ifdef _WIN32
  const HANDLE handle = CreateFileW(
      file.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
      OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_SEQUENTIAL_SCAN,
      nullptr);
  if (handle == INVALID_HANDLE_VALUE) {
    return std::nullopt;
  }
  struct Closer {
    HANDLE h;
    ~Closer() {
      if (h != INVALID_HANDLE_VALUE) {
        CloseHandle(h);
      }
    }
  } closer{handle};
  FILE_ATTRIBUTE_TAG_INFO tag{};
  if (!GetFileInformationByHandleEx(handle, FileAttributeTagInfo, &tag,
                                    sizeof tag) ||
      (tag.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0 ||
      ((tag.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0 &&
       IsReparseTagNameSurrogate(tag.ReparseTag))) {
    return std::nullopt;
  }
  HANDLE out_handle = INVALID_HANDLE_VALUE;
  Closer out_closer{INVALID_HANDLE_VALUE};
  if (copy_to) {
    out_handle = CreateFileW(
        copy_to->c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (out_handle == INVALID_HANDLE_VALUE) {
      return std::nullopt;
    }
    out_closer.h = out_handle;
  }
  constexpr DWORD block = DWORD{1} << 20;
  thread_local const std::unique_ptr<char[]> buffer(new char[block]);
  uint64_t total = 0;
  while (total < limit) {
    const auto want =
        static_cast<DWORD>(std::min<uint64_t>(block, limit - total));
    DWORD got = 0;
    if (!ReadFile(handle, buffer.get(), want, &got, nullptr)) {
      return std::nullopt;
    }
    if (got == 0) {
      break;
    }
    total += got;
    if (bytes_streamed) {
      *bytes_streamed += got;
    }
    raw.update(buffer.get(), got);
    if (prod) {
      prod->update(buffer.get(), got);
    }
    if (out_handle != INVALID_HANDLE_VALUE) {
      DWORD written_total = 0;
      while (written_total < got) {
        DWORD chunk = 0;
        if (!WriteFile(out_handle, buffer.get() + written_total,
                       got - written_total, &chunk, nullptr) ||
            chunk == 0) {
          return std::nullopt;
        }
        written_total += chunk;
      }
    }
  }
  if (total == limit) {
    char extra = 0;
    DWORD got = 0;
    if (!ReadFile(handle, &extra, 1, &got, nullptr) || got != 0) {
      return std::nullopt;
    }
  }
  if (out_handle != INVALID_HANDLE_VALUE) {
    const bool closed = CloseHandle(out_handle) != 0;
    out_closer.h = INVALID_HANDLE_VALUE;
    if (!closed) {
      return std::nullopt;
    }
  }
  DualHash out;
  out.size = total;
  out.raw = raw.digest();
  if (prod) {
    out.product = prod->digest();
  }
  return out;
#else
  int fd = -1;
  do {
    fd = ::open(file.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
  } while (fd < 0 && errno == EINTR);
  if (fd < 0) {
    return std::nullopt;
  }
  struct FdCloser {
    int fd;
    ~FdCloser() {
      if (fd >= 0) {
        ::close(fd);
      }
    }
  } in_closer{fd};
  struct stat st{};
  if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
    return std::nullopt;
  }
  int out_fd = -1;
  FdCloser out_closer{-1};
  if (copy_to) {
    do {
      out_fd =
          ::open(copy_to->c_str(),
                 O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0666);
    } while (out_fd < 0 && errno == EINTR);
    if (out_fd < 0) {
      return std::nullopt;
    }
    out_closer.fd = out_fd;
  }
  std::array<char, 65536> buffer{};
  uint64_t total = 0;
  while (total < limit) {
    const auto want =
        static_cast<size_t>(std::min<uint64_t>(buffer.size(), limit - total));
    ssize_t got = -1;
    do {
      got = ::read(fd, buffer.data(), want);
    } while (got < 0 && errno == EINTR);
    if (got < 0) {
      return std::nullopt;
    }
    if (got == 0) {
      break;
    }
    total += static_cast<uint64_t>(got);
    if (bytes_streamed) {
      *bytes_streamed += static_cast<uint64_t>(got);
    }
    raw.update(buffer.data(), static_cast<size_t>(got));
    if (prod) {
      prod->update(buffer.data(), static_cast<size_t>(got));
    }
    if (out_fd >= 0) {
      size_t written_total = 0;
      while (written_total < static_cast<size_t>(got)) {
        const ssize_t chunk = ::write(out_fd, buffer.data() + written_total,
                                      static_cast<size_t>(got) - written_total);
        if (chunk < 0 && errno == EINTR) {
          continue;
        }
        if (chunk <= 0) {
          return std::nullopt;
        }
        written_total += static_cast<size_t>(chunk);
      }
    }
  }
  if (total == limit) {
    char extra = 0;
    ssize_t got = -1;
    do {
      got = ::read(fd, &extra, 1);
    } while (got < 0 && errno == EINTR);
    if (got != 0) {
      return std::nullopt;
    }
  }
  if (out_fd >= 0) {
    const bool closed = ::close(out_fd) == 0;
    out_closer.fd = -1;
    if (!closed) {
      return std::nullopt;
    }
  }
  DualHash out;
  out.size = total;
  out.raw = raw.digest();
  if (prod) {
    out.product = prod->digest();
  }
  return out;
#endif
}

std::optional<DualHash> hash_regular_file(const fs::path& file, uint64_t limit,
                                          const Digest* product_secret) {
  return stream_regular_file(file, limit, product_secret, nullptr);
}

bool atomic_publish_best_effort(const fs::path& staged,
                                const fs::path& destination) {
  std::error_code ec;
  for (int attempt = 0;; ++attempt) {
    fs::rename(staged, destination, ec);
    if (!ec) {
      return true;
    }
    if (attempt == 5) {
      break;
    }
#ifdef _WIN32
    std::this_thread::sleep_for(std::chrono::milliseconds(4));
#else
    break;
#endif
  }
  // Fall back to publish_file (handles overwrite on Windows via
  // ReplaceFile/MoveFileEx).
  try {
    PublishFile(staged, destination);
    return true;
  } catch (const std::exception&) {
    std::error_code ignored;
    fs::remove(staged, ignored);
    return false;
  }
}

bool write_and_publish_best_effort(const fs::path& destination,
                                   const std::string& content) {
  std::error_code ec;
  fs::create_directories(destination.parent_path(), ec);
  if (ec) {
    return false;
  }
  const fs::path staged =
      destination.parent_path() /
      ("." + destination.filename().string() + ".tmp-" + unique_temp_suffix());
  try {
    StageFile(staged, content, destination);
  } catch (const std::exception&) {
    std::error_code ignored;
    fs::remove(staged, ignored);
    return false;
  }
  return atomic_publish_best_effort(staged, destination);
}

// Symlink-safe best-effort mtime touch so actively used cache entries stay hot
// for LRU eviction.
void touch_mtime_best_effort(const fs::path& file) {
#ifdef _WIN32
  const HANDLE handle = CreateFileW(
      file.c_str(), FILE_WRITE_ATTRIBUTES,
      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
      OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
  if (handle == INVALID_HANDLE_VALUE) {
    return;
  }
  FILE_ATTRIBUTE_TAG_INFO tag{};
  if (GetFileInformationByHandleEx(handle, FileAttributeTagInfo, &tag,
                                   sizeof tag) &&
      (tag.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0 &&
      ((tag.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) == 0 ||
       !IsReparseTagNameSurrogate(tag.ReparseTag))) {
    FILETIME ft{};
    GetSystemTimeAsFileTime(&ft);
    SetFileTime(handle, nullptr, nullptr, &ft);
  }
  CloseHandle(handle);
#else
  (void)::utimensat(AT_FDCWD, file.c_str(), nullptr, AT_SYMLINK_NOFOLLOW);
#endif
}

std::optional<std::string> read_regular_file_bounded(const fs::path& file,
                                                     size_t limit) {
#ifdef _WIN32
  const HANDLE handle = CreateFileW(
      file.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
      OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_SEQUENTIAL_SCAN,
      nullptr);
  if (handle == INVALID_HANDLE_VALUE) {
    return std::nullopt;
  }
  struct Closer {
    HANDLE h;
    ~Closer() {
      if (h != INVALID_HANDLE_VALUE) {
        CloseHandle(h);
      }
    }
  } closer{handle};
  FILE_ATTRIBUTE_TAG_INFO tag{};
  if (!GetFileInformationByHandleEx(handle, FileAttributeTagInfo, &tag,
                                    sizeof tag) ||
      (tag.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0 ||
      ((tag.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0 &&
       IsReparseTagNameSurrogate(tag.ReparseTag))) {
    return std::nullopt;
  }
  LARGE_INTEGER size{};
  if (!GetFileSizeEx(handle, &size) || size.QuadPart < 0 ||
      static_cast<uint64_t>(size.QuadPart) > limit) {
    return std::nullopt;
  }
  std::string out;
  out.reserve(static_cast<size_t>(size.QuadPart));
  std::array<char, 65536> buf{};
  for (;;) {
    DWORD got = 0;
    if (!ReadFile(handle, buf.data(), static_cast<DWORD>(buf.size()), &got,
                  nullptr)) {
      return std::nullopt;
    }
    if (got == 0) {
      break;
    }
    if (out.size() + got > limit) {
      return std::nullopt;
    }
    out.append(buf.data(), got);
  }
  return out;
#else
  int fd = -1;
  do {
    fd = ::open(file.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
  } while (fd < 0 && errno == EINTR);
  if (fd < 0) {
    return std::nullopt;
  }
  struct FdCloser {
    int fd;
    ~FdCloser() {
      if (fd >= 0) {
        ::close(fd);
      }
    }
  } closer{fd};
  struct stat st{};
  if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0 ||
      static_cast<uint64_t>(st.st_size) > limit) {
    return std::nullopt;
  }
  std::string out;
  out.reserve(static_cast<size_t>(st.st_size));
  std::array<char, 65536> buf{};
  for (;;) {
    ssize_t got = 0;
    do {
      got = ::read(fd, buf.data(), buf.size());
    } while (got < 0 && errno == EINTR);
    if (got < 0) {
      return std::nullopt;
    }
    if (got == 0) {
      break;
    }
    if (out.size() + static_cast<size_t>(got) > limit) {
      return std::nullopt;
    }
    out.append(buf.data(), static_cast<size_t>(got));
  }
  return out;
#endif
}

}  // namespace crux::stdlib_internal
