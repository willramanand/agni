#include "platform/FileStat.hpp"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <optional>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>  // IWYU pragma: keep
#else
#include <sys/stat.h>
#endif

namespace Agni {

namespace fs = std::filesystem;

std::optional<FileStatMeta> QueryFileStat(const fs::path& file) {
#ifdef _WIN32
  const HANDLE handle = CreateFileW(
      file.c_str(), FILE_READ_ATTRIBUTES,
      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
      OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
  if (handle == INVALID_HANDLE_VALUE) {
    return std::nullopt;
  }
  struct Closer {
    HANDLE handle;
    ~Closer() { CloseHandle(handle); }
  } closer{handle};
  FILE_ATTRIBUTE_TAG_INFO tag{};
  if (!GetFileInformationByHandleEx(handle, FileAttributeTagInfo, &tag,
                                    sizeof tag) ||
      (tag.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0 ||
      ((tag.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0 &&
       IsReparseTagNameSurrogate(tag.ReparseTag))) {
    return std::nullopt;
  }
  BY_HANDLE_FILE_INFORMATION info{};
  if (!GetFileInformationByHandle(handle, &info) ||
      (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
    return std::nullopt;
  }
  auto filetime_to_unix_ns = [](uint64_t ft100) -> int64_t {
    constexpr uint64_t kUnixEpochTicks = 116444736000000000ULL;
    if (ft100 >= kUnixEpochTicks &&
        (ft100 - kUnixEpochTicks) <=
            static_cast<uint64_t>(std::numeric_limits<int64_t>::max()) /
                100ULL) {
      return static_cast<int64_t>((ft100 - kUnixEpochTicks) * 100ULL);
    }
    return 0;
  };
  FileStatMeta meta;
  // Prefer 128-bit FILE_ID_INFO (ReFS / NTFS) when supported, falling back to
  // 64-bit BY_HANDLE_FILE_INFORMATION on older filesystems.
  FILE_ID_INFO fid{};
  if (GetFileInformationByHandleEx(handle, FileIdInfo, &fid, sizeof fid)) {
    meta.dev = static_cast<uint64_t>(fid.VolumeSerialNumber);
    uint64_t lo = 0;
    uint64_t hi = 0;
    for (size_t b = 0; b < 8; ++b) {
      lo |= static_cast<uint64_t>(fid.FileId.Identifier[b]) << (8U * b);
      hi |= static_cast<uint64_t>(fid.FileId.Identifier[8 + b]) << (8U * b);
    }
    meta.file_id_lo = lo;
    meta.file_id_hi = hi;
  } else {
    meta.dev = static_cast<uint64_t>(info.dwVolumeSerialNumber);
    meta.file_id_lo = (static_cast<uint64_t>(info.nFileIndexHigh) << 32U) |
                      static_cast<uint64_t>(info.nFileIndexLow);
    meta.file_id_hi = 0;
  }
  meta.size = (static_cast<uint64_t>(info.nFileSizeHigh) << 32U) |
              static_cast<uint64_t>(info.nFileSizeLow);
  FILE_BASIC_INFO basic{};
  if (GetFileInformationByHandleEx(handle, FileBasicInfo, &basic,
                                   sizeof basic)) {
    meta.mtime_ns = basic.LastWriteTime.QuadPart > 0
                        ? filetime_to_unix_ns(static_cast<uint64_t>(
                              basic.LastWriteTime.QuadPart))
                        : 0;
    meta.ctime_ns = basic.ChangeTime.QuadPart > 0
                        ? filetime_to_unix_ns(
                              static_cast<uint64_t>(basic.ChangeTime.QuadPart))
                        : 0;
  } else {
    const uint64_t ft100 =
        (static_cast<uint64_t>(info.ftLastWriteTime.dwHighDateTime) << 32U) |
        static_cast<uint64_t>(info.ftLastWriteTime.dwLowDateTime);
    meta.mtime_ns = filetime_to_unix_ns(ft100);
    meta.ctime_ns = 0;
  }
  return meta;
#else
  struct stat st{};
  if (::lstat(file.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) {
    return std::nullopt;
  }
  auto timespec_to_ns = [](int64_t sec, int64_t nsec) -> int64_t {
    if (sec > 0 &&
        sec < std::numeric_limits<int64_t>::max() / 1'000'000'000LL) {
      return sec * 1'000'000'000LL + nsec;
    }
    return 0;
  };
  FileStatMeta meta;
  meta.dev = static_cast<uint64_t>(st.st_dev);
  meta.file_id_lo = static_cast<uint64_t>(st.st_ino);
  meta.file_id_hi = 0;
  meta.size = static_cast<uint64_t>(st.st_size);
#if defined(__APPLE__)
  meta.mtime_ns = timespec_to_ns(static_cast<int64_t>(st.st_mtimespec.tv_sec),
                                 static_cast<int64_t>(st.st_mtimespec.tv_nsec));
  meta.ctime_ns = timespec_to_ns(static_cast<int64_t>(st.st_ctimespec.tv_sec),
                                 static_cast<int64_t>(st.st_ctimespec.tv_nsec));
#else
  meta.mtime_ns = timespec_to_ns(static_cast<int64_t>(st.st_mtim.tv_sec),
                                 static_cast<int64_t>(st.st_mtim.tv_nsec));
  meta.ctime_ns = timespec_to_ns(static_cast<int64_t>(st.st_ctim.tv_sec),
                                 static_cast<int64_t>(st.st_ctim.tv_nsec));
#endif
  return meta;
#endif
}

}  // namespace Agni
