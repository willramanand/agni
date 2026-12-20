#ifndef AGNI_SRC_PLATFORM_FILE_STAT_H_
#define AGNI_SRC_PLATFORM_FILE_STAT_H_

#include <cstdint>
#include <filesystem>
#include <optional>

namespace crux {

struct FileStatMeta {
  std::uint64_t dev = 0;  // Windows: VolumeSerialNumber; POSIX: st_dev
  std::uint64_t file_id_lo =
      0;  // Windows: 128-bit FileId low / 64-bit FileIndex; POSIX: st_ino
  std::uint64_t file_id_hi =
      0;  // Windows: 128-bit FileId high (0 when 64-bit); POSIX: 0
  std::uint64_t size = 0;
  std::int64_t mtime_ns =
      0;  // nanoseconds since Unix epoch (WriteTime / st_mtim)
  std::int64_t ctime_ns =
      0;  // nanoseconds since Unix epoch (ChangeTime / st_ctim)
  bool operator==(const FileStatMeta&) const = default;
};

// Return metadata only for a regular file. Reject links and directories.
std::optional<FileStatMeta> QueryFileStat(const std::filesystem::path& file);

}  // namespace crux

#endif  // AGNI_SRC_PLATFORM_FILE_STAT_H_
