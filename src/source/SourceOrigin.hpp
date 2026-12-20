#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>

#include "base/FileMetadata.hpp"

namespace Agni
{

// Both observations belong to a particular revision. Replace them together
// when installing edited bytes, and restore them together on rollback.
struct SourceOrigin
{
    // Editor loads only (a SourceProvider given): the disk file's (size, write
    // time), equal just before and just after the loader read it, so a write
    // during the read cannot hide behind a later stamp (D241 root recheck base).
    // Unset for open documents, the CLI, or when the two stamps differ.
    struct DiskStamp
    {
        std::uintmax_t m_Size = 0;
        std::filesystem::file_time_type m_Time{};
    };
    std::optional<DiskStamp> m_DiskStamp;
    // Phase 4A: FileStatMeta captured when this unit's bytes were read (for
    // mid-build edit detection before storing into WarmProgramCache).
    std::optional<FileStatMeta> m_ReadStat;
};

} // namespace Agni
