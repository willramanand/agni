#ifndef AGNI_SRC_CACHE_FILES_H_
#define AGNI_SRC_CACHE_FILES_H_

#include <cstddef>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

#include "base/digest.h"

namespace crux {

bool write_regular_cache_file(const std::filesystem::path& dir,
                              std::string_view name, std::string_view label,
                              std::string_view bytes);
std::optional<std::string> read_regular_cache_file(
    const std::filesystem::path& file, std::string_view label,
    size_t max_bytes);

namespace cache_internal {
bool atomic_write_file(const std::filesystem::path& dir,
                       const std::string& name, std::string_view label,
                       const std::string& content);
}  // namespace cache_internal

}  // namespace crux

#endif  // AGNI_SRC_CACHE_FILES_H_
