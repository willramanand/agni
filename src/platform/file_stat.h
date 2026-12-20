#ifndef AGNI_SRC_PLATFORM_FILE_STAT_H_
#define AGNI_SRC_PLATFORM_FILE_STAT_H_

#include <filesystem>
#include <optional>

#include "base/file_metadata.h"

namespace Agni {

// Return metadata only for a regular file. Reject links and directories.
std::optional<FileStatMeta> QueryFileStat(const std::filesystem::path& file);

}  // namespace Agni

#endif  // AGNI_SRC_PLATFORM_FILE_STAT_H_
