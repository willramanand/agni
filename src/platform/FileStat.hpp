#pragma once

#include <filesystem>
#include <optional>

#include "base/FileMetadata.hpp"

namespace Agni {

// Return metadata only for a regular file. Reject links and directories.
std::optional<FileStatMeta> QueryFileStat(const std::filesystem::path& file);

}  // namespace Agni
