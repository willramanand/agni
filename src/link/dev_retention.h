#ifndef AGNI_SRC_LINK_DEV_RETENTION_H_
#define AGNI_SRC_LINK_DEV_RETENTION_H_

#include <filesystem>
#include <string_view>

namespace crux {

namespace link_internal {
void TrimDevDepsCache(const std::filesystem::path& deps_dir,
                      std::string_view keep_key32);
}  // namespace link_internal

}  // namespace crux

#endif  // AGNI_SRC_LINK_DEV_RETENTION_H_
