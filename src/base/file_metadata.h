#ifndef AGNI_SRC_BASE_FILE_METADATA_H_
#define AGNI_SRC_BASE_FILE_METADATA_H_

#include <cstdint>

namespace Agni {

// The observation is a value. Only the platform layer queries a file by path.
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

}  // namespace Agni

#endif  // AGNI_SRC_BASE_FILE_METADATA_H_
