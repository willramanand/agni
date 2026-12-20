#pragma once

#include <cstdint>

namespace Agni
{

// The observation is a value. Only the platform layer queries a file by path.
struct FileStatMeta
{
    std::uint64_t m_Dev = 0;      // Windows: VolumeSerialNumber; POSIX: st_dev
    std::uint64_t m_FileIdLo = 0; // Windows: 128-bit FileId low / 64-bit FileIndex; POSIX: st_ino
    std::uint64_t m_FileIdHi = 0; // Windows: 128-bit FileId high (0 when 64-bit); POSIX: 0
    std::uint64_t m_Size = 0;
    std::int64_t m_MtimeNs = 0; // nanoseconds since Unix epoch (WriteTime / st_mtim)
    std::int64_t m_CtimeNs = 0; // nanoseconds since Unix epoch (ChangeTime / st_ctim)
    auto operator==(const FileStatMeta&) const -> bool = default;
};

} // namespace Agni
