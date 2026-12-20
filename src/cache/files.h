#ifndef AGNI_SRC_CACHE_FILES_H_
#define AGNI_SRC_CACHE_FILES_H_

#include <cstddef>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

#include "base/Digest.hpp"

namespace Agni {

bool WriteRegularCacheFile(const std::filesystem::path& dir,
                           std::string_view name, std::string_view label,
                           std::string_view bytes);
std::optional<std::string> ReadRegularCacheFile(
    const std::filesystem::path& file, std::string_view label,
    size_t max_bytes);

namespace cache_internal {
bool AtomicWriteFile(const std::filesystem::path& dir, const std::string& name,
                     std::string_view label, const std::string& content);
}  // namespace cache_internal

}  // namespace Agni

#endif  // AGNI_SRC_CACHE_FILES_H_
