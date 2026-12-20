#pragma once

#include <filesystem>
#include <string_view>

namespace Agni {

namespace link_internal {
void TrimDevDepsCache(const std::filesystem::path& deps_dir,
                      std::string_view keep_key32);
}  // namespace link_internal

}  // namespace Agni
