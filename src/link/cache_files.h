#ifndef AGNI_SRC_LINK_CACHE_FILES_H_
#define AGNI_SRC_LINK_CACHE_FILES_H_

#include <cstddef>
#include <filesystem>
#include <string>

namespace Agni {

constexpr std::size_t kStdBundleMaxMetaBytes = 512;
constexpr std::size_t kDevDepsMaxMetaBytes = 1024;
namespace link_internal {
std::string BundleUniqueSuffix();
bool PublishBundleBestEffort(const std::filesystem::path& staged,
                             const std::filesystem::path& dest);
}  // namespace link_internal

}  // namespace Agni

#endif  // AGNI_SRC_LINK_CACHE_FILES_H_
