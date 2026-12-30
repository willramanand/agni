#pragma once

#include <cstddef>
#include <filesystem>
#include <string>

namespace Agni
{

constexpr std::size_t k_StdBundleMaxMetaBytes = 512;
constexpr std::size_t k_DevDepsMaxMetaBytes = 1024;
namespace LinkInternal
{
auto BundleUniqueSuffix() -> std::string;
auto PublishBundleBestEffort(const std::filesystem::path& staged, const std::filesystem::path& dest) -> bool;
} // namespace LinkInternal

} // namespace Agni
