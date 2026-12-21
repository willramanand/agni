#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>

namespace Agni::Project::Internal
{

auto BoundedFileDigest(const std::filesystem::path& file, uintmax_t limit, bool* dynamicCrt = nullptr)
    -> std::optional<std::string>;

} // namespace Agni::Project::Internal
