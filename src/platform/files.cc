#include "platform/files.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <expected>
#include <filesystem>
#include <fstream>
#include <ios>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#include "platform/environment.h"

#ifdef _WIN32
#include <chrono>
#include <thread>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>  // IWYU pragma: keep
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <climits>
#endif

namespace crux {

namespace {
// HX1.7: `path` (canonical) is `root` or below it, component-wise; Windows
// compares case-insensitively (the final path's case can differ from the root's
// spelling).
bool UnderRoot(const std::filesystem::path& path,
               const std::filesystem::path& root) {
  auto r = root.begin(), p = path.begin();
  for (; r != root.end(); ++r, ++p) {
    if (p == path.end()) {
      return false;
    }
#ifdef _WIN32
    if (_wcsicmp(r->c_str(), p->c_str()) != 0) {
      return false;
    }
#else
    if (*r != *p) {
      return false;
    }
#endif
  }
  return true;
}
#ifdef _WIN32
// The handle's own path as the OS resolved it (links, junctions and swaps
// included); empty when it cannot be read.
std::filesystem::path HandlePath(HANDLE file) {
  std::wstring buffer(512, L'\0');
  for (int attempt = 0; attempt < 2; ++attempt) {
    const DWORD size = GetFinalPathNameByHandleW(
        file, buffer.data(), static_cast<DWORD>(buffer.size()),
        FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    if (size == 0) {
      return {};
    }
    if (size < buffer.size()) {
      buffer.resize(size);
      if (buffer.rfind(L"\\\\?\\UNC\\", 0) == 0) {
        return L"\\\\" + buffer.substr(8);
      }
      if (buffer.rfind(L"\\\\?\\", 0) == 0) {
        return buffer.substr(4);
      }
      return buffer;
    }
    buffer.assign(size, L'\0');
  }
  return {};
}
#else
std::filesystem::path HandlePath(int file) {
#if defined(__linux__)
  std::error_code error;
  auto path = std::filesystem::read_symlink(
      "/proc/self/fd/" + std::to_string(file), error);
  return error ? std::filesystem::path() : path;
#elif defined(__APPLE__)
  char buffer[PATH_MAX];
  return ::fcntl(file, F_GETPATH, buffer) == 0 ? std::filesystem::path(buffer)
                                               : std::filesystem::path();
#else
  (void)file;
  return {};
#endif
}
#endif

BoundedRead ReadBoundedIn(const std::filesystem::path& path, size_t limit,
                          const std::filesystem::path* confine) {
  BoundedRead result;
  // Stat first: refuse anything but a regular file before opening it (opening a
  // FIFO or a device can block or never end).
  std::error_code error;
  const auto status = std::filesystem::status(path, error);
  if (error || !std::filesystem::exists(status)) {
    return result;
  }
  if (!std::filesystem::is_regular_file(status)) {
    result.status = BoundedRead::kNotRegular;
    return result;
  }
  // The handle is re-checked after opening, so a path swapped after the stat is
  // still refused.
  const size_t wanted = limit == SIZE_MAX ? limit : limit + 1;
  std::string text;
#ifdef _WIN32
  HANDLE file =
      CreateFileW(path.c_str(), GENERIC_READ,
                  FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                  nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (file == INVALID_HANDLE_VALUE) {
    return result;
  }
  BY_HANDLE_FILE_INFORMATION information{};
  if (GetFileType(file) != FILE_TYPE_DISK ||
      !GetFileInformationByHandle(file, &information) ||
      (information.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
    CloseHandle(file);
    result.status = BoundedRead::kNotRegular;
    return result;
  }
  if (confine) {
    // The opened file, not the path checked earlier: a component swapped for a
    // junction / link since then shows in the handle's final path; a second
    // name is a hard link.
    const auto opened = HandlePath(file);
    const auto verdict =
        opened.empty() || !UnderRoot(opened, *confine) ? BoundedRead::kOutside
        : information.nNumberOfLinks != 1              ? BoundedRead::kHardLink
                                                       : BoundedRead::kOk;
    if (verdict != BoundedRead::kOk) {
      CloseHandle(file);
      result.status = verdict;
      return result;
    }
  }
  const auto size =
      (uint64_t{information.nFileSizeHigh} << 32) | information.nFileSizeLow;
  if (size > limit) {
    CloseHandle(file);
    result.status = BoundedRead::kTooLarge;
    return result;
  }
  text.resize(std::min<uint64_t>(size + 1, wanted));
  size_t total = 0;
  while (true) {
    if (total == text.size()) {
      if (text.size() >= wanted) {
        break;
      }
      text.resize(std::min(wanted, text.size() * 2 + 4096));
    }
    DWORD chunk = 0;
    const auto request =
        static_cast<DWORD>(std::min<size_t>(text.size() - total, 1u << 20));
    if (!ReadFile(file, text.data() + total, request, &chunk, nullptr)) {
      CloseHandle(file);
      return result;
    }
    if (chunk == 0) {
      break;
    }
    total += chunk;
  }
  CloseHandle(file);
#else
  int file = -1;
  do {
    // Non-blocking: a FIFO swapped in after the stat must not block the open.
    // Confined: the last component must not have become a link either.
    file = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOCTTY | O_NONBLOCK |
                                    (confine ? O_NOFOLLOW : 0));
  } while (file < 0 && errno == EINTR);
  if (file < 0) {
    if (confine && errno == ELOOP) {
      result.status = BoundedRead::kOutside;
    }
    return result;
  }
  struct stat information{};
  if (::fstat(file, &information) != 0 || !S_ISREG(information.st_mode)) {
    ::close(file);
    result.status = BoundedRead::kNotRegular;
    return result;
  }
  if (confine) {
    const auto opened = HandlePath(file);
    const auto verdict = opened.empty() || !UnderRoot(opened, *confine)
                             ? BoundedRead::kOutside
                         : information.st_nlink != 1 ? BoundedRead::kHardLink
                                                     : BoundedRead::kOk;
    if (verdict != BoundedRead::kOk) {
      ::close(file);
      result.status = verdict;
      return result;
    }
  }
  if (static_cast<uint64_t>(information.st_size) > limit) {
    ::close(file);
    result.status = BoundedRead::kTooLarge;
    return result;
  }
  text.resize(std::min<uint64_t>(static_cast<uint64_t>(information.st_size) + 1,
                                 wanted));
  size_t total = 0;
  while (true) {
    if (total == text.size()) {
      if (text.size() >= wanted) {
        break;
      }
      text.resize(std::min(wanted, text.size() * 2 + 4096));
    }
    const auto chunk = ::read(file, text.data() + total, text.size() - total);
    if (chunk < 0 && errno == EINTR) {
      continue;
    }
    if (chunk < 0) {
      ::close(file);
      return result;
    }
    if (chunk == 0) {
      break;
    }
    total += static_cast<size_t>(chunk);
  }
  ::close(file);
#endif
  // A file that grew after the size check is caught here: never more than limit
  // + 1 bytes.
  if (total > limit) {
    result.status = BoundedRead::kTooLarge;
    return result;
  }
  text.resize(total);
  result.status = BoundedRead::kOk;
  result.text = std::move(text);
  return result;
}
}  // namespace
BoundedRead ReadBounded(const std::filesystem::path& path, size_t limit) {
  return ReadBoundedIn(path, limit, nullptr);
}
std::optional<FileIdentity> GetFileIdentity(const std::filesystem::path& path) {
  FileIdentity identity;
#ifdef _WIN32
  // As the MSVC STL's equivalent(): attributes-only open that follows links,
  // FILE_ID_INFO, else the volume serial + 64-bit index of
  // BY_HANDLE_FILE_INFORMATION.
  HANDLE file =
      CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES,
                  FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                  nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
  if (file == INVALID_HANDLE_VALUE) {
    return std::nullopt;
  }
  FILE_ID_INFO id_info{};
  bool known = false;
  if (GetFileInformationByHandleEx(file, FileIdInfo, &id_info,
                                   sizeof id_info)) {
    identity.volume = id_info.VolumeSerialNumber;
    static_assert(sizeof id_info.FileId.Identifier == sizeof identity.id);
    std::memcpy(identity.id.data(), id_info.FileId.Identifier,
                identity.id.size());
    known = true;
  } else if (GetLastError() == ERROR_INVALID_PARAMETER) {
    BY_HANDLE_FILE_INFORMATION information{};
    if (GetFileInformationByHandle(file, &information)) {
      identity.volume = information.dwVolumeSerialNumber;
      const uint64_t index =
          (static_cast<uint64_t>(information.nFileIndexHigh) << 32U) |
          information.nFileIndexLow;
      std::memcpy(identity.id.data(), &index, sizeof index);
      known = true;
    }
  }
  CloseHandle(file);
  if (!known) {
    return std::nullopt;
  }
#else
  struct stat information{};
  if (::stat(path.c_str(), &information) != 0) {
    return std::nullopt;
  }
  identity.volume = static_cast<uint64_t>(information.st_dev);
  const auto inode = static_cast<uint64_t>(information.st_ino);
  std::memcpy(identity.id.data(), &inode, sizeof inode);
#endif
  return identity;
}
BoundedRead ReadBoundedConfined(const std::filesystem::path& path, size_t limit,
                                const std::filesystem::path& root) {
  return ReadBoundedIn(path, limit, &root);
}
void InternalRaceHook(const char* name) {
  static std::atomic<bool> done{false};
  const auto spec = TryEnvironmentValue(name);
  if (!spec || !*spec || done.exchange(true)) {
    return;
  }
  const auto bar = (*spec)->find('|');
  if (bar == std::string::npos) {
    return;
  }
  const auto utf8 = [](const std::string& text) {
    return std::filesystem::path(std::u8string(
        reinterpret_cast<const char8_t*>(text.data()), text.size()));
  };
  const auto target = utf8((*spec)->substr(0, bar));
  std::error_code ignored;
  std::filesystem::rename(target, std::filesystem::path(target).concat(".gone"),
                          ignored);
  std::filesystem::rename(utf8((*spec)->substr(bar + 1)), target, ignored);
}
std::expected<std::string, std::string> TryReadWholeFile(
    const std::filesystem::path& path, size_t limit) {
  auto read = ReadBounded(path, limit);
  switch (read.status) {
    case BoundedRead::kOk:
      return std::move(read.text);
    case BoundedRead::kTooLarge:
      return std::unexpected(path.string() + " exceeds the " +
                             std::to_string(limit) + "-byte read limit");
    case BoundedRead::kNotRegular:
      return std::unexpected(path.string() + " is not a regular file");
    case BoundedRead::kUnreadable:
    case BoundedRead::kOutside:
    case BoundedRead::kHardLink:
      break;
  }
  return std::unexpected("cannot read " + path.string());
}
// Wave R6: remove once callers use Try*
std::string ReadWholeFile(const std::filesystem::path& path, size_t limit) {
  auto read = TryReadWholeFile(path, limit);
  if (!read) {
    throw std::runtime_error(read.error());
  }
  return std::move(*read);
}
std::expected<void, std::string> TryStageFile(
    const std::filesystem::path& staged, const std::string& text,
    [[maybe_unused]] const std::filesystem::path& like) {
  // A leftover staging entry is removed by name and never followed: writing
  // through a planted symlink or hard link would overwrite whatever it points
  // at. A directory is left in place, so the exclusive create below fails
  // closed.
  std::error_code error;
  const auto existing = std::filesystem::symlink_status(staged, error);
  if (!error && std::filesystem::exists(existing) &&
      !std::filesystem::is_directory(existing)) {
    std::filesystem::remove(staged, error);
  }
  const auto failed = [&](const std::string& reason) {
    return std::unexpected("cannot stage " + staged.string() + ": " + reason);
  };
#ifdef _WIN32
  HANDLE file = CreateFileW(
      staged.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
      FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
  if (file == INVALID_HANDLE_VALUE) {
    return failed("the file already exists or cannot be created");
  }
  size_t total = 0;
  bool written = true;
  while (written && total < text.size()) {
    DWORD chunk = 0;
    const auto request =
        static_cast<DWORD>(std::min<size_t>(text.size() - total, 1u << 20));
    written = WriteFile(file, text.data() + total, request, &chunk, nullptr) &&
              chunk != 0;
    total += chunk;
  }
  written = CloseHandle(file) && written;
#else
  int file = -1;
  do {
    file = ::open(staged.c_str(),
                  O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0666);
  } while (file < 0 && errno == EINTR);
  if (file < 0) {
    return failed("the file already exists or cannot be created");
  }
  bool written = true;
  // The replacement keeps the target's permission bits (a 0600 lock stays
  // 0600).
  struct stat target{};
  if (::lstat(like.c_str(), &target) == 0 && S_ISREG(target.st_mode)) {
    written = ::fchmod(file, target.st_mode & 07777) == 0;
  }
  size_t total = 0;
  while (written && total < text.size()) {
    const auto chunk = ::write(file, text.data() + total, text.size() - total);
    if (chunk < 0 && errno == EINTR) {
      continue;
    }
    written = chunk > 0;
    total += written ? static_cast<size_t>(chunk) : 0;
  }
  written = ::close(file) == 0 && written;
#endif
  if (!written) {
    std::filesystem::remove(staged, error);
    return failed("write failed");
  }
  return {};
}
// Wave R6: remove once callers use Try*
void StageFile(const std::filesystem::path& staged, const std::string& text,
               const std::filesystem::path& like) {
  if (const auto res = TryStageFile(staged, text, like); !res) {
    throw std::runtime_error(res.error());
  }
}
bool RemoveTreeOrWarn(const std::filesystem::path& path) {
  std::error_code error;
  std::filesystem::remove_all(path, error);
  if (!error) {
    return true;
  }
  std::fprintf(stderr, "warning: could not remove %s: %s\n",
               path.string().c_str(), error.message().c_str());
  return false;
}
namespace {
enum class Entry { kMissing, kPlain, kLink };
// The entry itself, never what it points at.
std::expected<Entry, std::string> InspectEntry(
    const std::filesystem::path& path) {
#ifdef _WIN32
  const DWORD attributes = GetFileAttributesW(path.c_str());
  if (attributes == INVALID_FILE_ATTRIBUTES) {
    const DWORD code = GetLastError();
    if (code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND) {
      return Entry::kMissing;
    }
    return std::unexpected("cannot inspect " + path.string() + " (error " +
                           std::to_string(code) + ")");
  }
  if (!(attributes & FILE_ATTRIBUTE_REPARSE_POINT)) {
    return Entry::kPlain;
  }
  // Only name surrogates (symlinks, junctions, mount points) redirect to
  // another path; other tags (cloud-file placeholders, deduplication, WOF
  // compression) stay where they are. A tag that cannot be read counts as a
  // link (fail closed).
  WIN32_FIND_DATAW data{};
  HANDLE find = FindFirstFileW(path.c_str(), &data);
  if (find == INVALID_HANDLE_VALUE) {
    return Entry::kLink;
  }
  FindClose(find);
  return IsReparseTagNameSurrogate(data.dwReserved0) ? Entry::kLink
                                                     : Entry::kPlain;
#else
  struct stat entry{};
  if (::lstat(path.c_str(), &entry) != 0) {
    if (errno == ENOENT) {
      return Entry::kMissing;
    }
    return std::unexpected("cannot inspect " + path.string() + ": " +
                           std::strerror(errno));
  }
  return S_ISLNK(entry.st_mode) ? Entry::kLink : Entry::kPlain;
#endif
}
}  // namespace
std::expected<void, std::string> TryRequireNoLinks(
    const std::filesystem::path& base, const std::filesystem::path& relative,
    std::string_view what) {
  auto at = base;
  for (const auto& component : relative.relative_path()) {
    if (component.empty() || component == ".") {
      continue;
    }
    at = at.empty() ? component : at / component;
    const auto entry = InspectEntry(at);
    if (!entry) {
      return std::unexpected(entry.error());
    }
    switch (*entry) {
      case Entry::kMissing:
        return {};
      case Entry::kLink:
        return std::unexpected("refusing to use " + std::string(what) + " " +
                               (base / relative).string() + ": " + at.string() +
                               " is a symbolic link or junction, which could "
                               "redirect writes and deletions "
                               "outside this directory; remove it (a build "
                               "directory is always a real "
                               "directory) or choose another location");
      case Entry::kPlain:
        break;
    }
  }
  return {};
}
// Wave R6: remove once callers use Try*
void RequireNoLinks(const std::filesystem::path& base,
                    const std::filesystem::path& relative,
                    std::string_view what) {
  if (const auto res = TryRequireNoLinks(base, relative, what); !res) {
    throw std::runtime_error(res.error());
  }
}
bool SamePath(const std::filesystem::path& a, const std::filesystem::path& b) {
  if (a == b) {
    return true;
  }
  std::error_code a_err, b_err, eq_err;
  if (std::filesystem::exists(a, a_err) && !a_err &&
      std::filesystem::exists(b, b_err) && !b_err) {
    const bool eq = std::filesystem::equivalent(a, b, eq_err);
    if (!eq_err) {
      return eq;
    }
  }
  std::error_code ca_err, cb_err;
  const auto ca = std::filesystem::weakly_canonical(a, ca_err);
  const auto cb = std::filesystem::weakly_canonical(b, cb_err);
  return !ca_err && !cb_err && ca == cb;
}
std::expected<void, std::string> TryWriteWholeFile(
    const std::filesystem::path& path, std::string_view text) {
  if (!path.parent_path().empty()) {
    std::error_code error;
    std::filesystem::create_directories(path.parent_path(), error);
    if (error) {
      return std::unexpected("cannot create parent directory for " +
                             path.string() + ": " + error.message());
    }
  }
  std::ofstream out(path, std::ios::binary);
  out << text;
  // Buffered data reaches the file only at close; a failed flush must not pass
  // silently.
  out.close();
  if (!out) {
    return std::unexpected("cannot write " + path.string());
  }
  return {};
}
// Wave R6: remove once callers use Try*
void WriteWholeFile(const std::filesystem::path& path, std::string_view text) {
  if (const auto res = TryWriteWholeFile(path, text); !res) {
    throw std::runtime_error(res.error());
  }
}
std::expected<void, std::string> TryPublishFile(
    const std::filesystem::path& staged,
    const std::filesystem::path& destination) {
  std::error_code error;
  std::filesystem::rename(staged, destination, error);
#ifdef _WIN32
  // Windows refuses to replace a file another process still holds open without
  // delete sharing: an executable that has just exited, an antivirus scan, an
  // indexer. Those holds are brief, so retry for up to about 3 s before
  // reporting the output as unreplaceable.
  for (int attempt = 0; error == std::errc::permission_denied && attempt < 30;
       ++attempt) {
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    error.clear();
    std::filesystem::rename(staged, destination, error);
  }
#endif
  if (error) {
    std::error_code ignored;
    std::filesystem::remove(staged, ignored);
    return std::unexpected("cannot replace " + destination.string() + ": " +
                           error.message());
  }
  return {};
}
// Wave R6: remove once callers use Try*
void PublishFile(const std::filesystem::path& staged,
                 const std::filesystem::path& destination) {
  if (const auto res = TryPublishFile(staged, destination); !res) {
    throw std::runtime_error(res.error());
  }
}
std::expected<void, std::string> TryReplaceFileContents(
    const std::filesystem::path& path, const std::string& text) {
  auto staged = path;
  staged += ".staged";
  // The name is predictable and may sit in an untrusted tree's cache slot:
  // TryStageFile unlinks a planted link there and creates the file exclusively,
  // never writing through it.
  if (!path.parent_path().empty()) {
    std::error_code error;
    std::filesystem::create_directories(path.parent_path(), error);
    if (error) {
      return std::unexpected("cannot create parent directory for " +
                             path.string() + ": " + error.message());
    }
  }
  if (const auto res = TryStageFile(staged, text, path); !res) {
    return res;
  }
  return TryPublishFile(staged, path);
}
// Wave R6: remove once callers use Try*
void ReplaceFileContents(const std::filesystem::path& path,
                         const std::string& text) {
  if (const auto res = TryReplaceFileContents(path, text); !res) {
    throw std::runtime_error(res.error());
  }
}

}  // namespace crux
