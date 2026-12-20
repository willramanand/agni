#pragma once

#include <filesystem>
#include <string_view>

namespace Agni
{

namespace LinkInternal
{
void TrimDevDepsCache(const std::filesystem::path& depsDir, std::string_view keepKey32);
} // namespace LinkInternal

} // namespace Agni
