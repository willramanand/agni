#pragma once

#include <cstddef>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

#include "base/Digest.hpp"

namespace Agni
{

auto WriteRegularCacheFile(const std::filesystem::path& dir, std::string_view name, std::string_view label,
                           std::string_view bytes) -> bool;
auto ReadRegularCacheFile(const std::filesystem::path& file, std::string_view label, size_t maxBytes)
    -> std::optional<std::string>;

namespace CacheInternal
{
auto AtomicWriteFile(const std::filesystem::path& dir, const std::string& name, std::string_view label,
                     const std::string& content) -> bool;
} // namespace CacheInternal

} // namespace Agni
