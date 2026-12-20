#ifndef AGNI_SRC_PACKAGE_COFF_RUNTIME_H_
#define AGNI_SRC_PACKAGE_COFF_RUNTIME_H_

#include <cstdint>
#include <optional>
#include <string>

#include <filesystem>

namespace crux::project::internal {

std::optional<std::string> BoundedFileDigest(const std::filesystem::path& file,
                                             uintmax_t limit,
                                             bool* dynamic_crt = nullptr);

}  // namespace crux::project::internal

#endif  // AGNI_SRC_PACKAGE_COFF_RUNTIME_H_
