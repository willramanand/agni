#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>

namespace Agni::project::internal {

std::optional<std::string> BoundedFileDigest(const std::filesystem::path& file,
                                             uintmax_t limit,
                                             bool* dynamic_crt = nullptr);

}  // namespace Agni::project::internal
