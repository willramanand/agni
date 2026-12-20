#pragma once

#include <filesystem>
#include <optional>

#include "base/FileMetadata.hpp"

namespace Agni
{

// Return metadata only for a regular file. Reject links and directories.
auto QueryFileStat(const std::filesystem::path& file) -> std::optional<FileStatMeta>;

} // namespace Agni
