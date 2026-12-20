#ifndef AGNI_SRC_PACKAGE_LOCK_FORMAT_H_
#define AGNI_SRC_PACKAGE_LOCK_FORMAT_H_

#include <cstdint>
#include <expected>
#include <filesystem>
#include <string_view>

#include "package/error.h"
#include "toml_include.hpp"

namespace crux::project::internal {

// H5.3a slice 2: agni.lock format 2 adds per-package `features`. VG G3a (PK.2):
// format 3 adds
// `[[c_source]]` pins & license metadata. G0.2: format 4 adds registry
// packages.
inline constexpr int64_t kLockFormatVersion = 3;

inline constexpr int64_t kLockRegistryFormatVersion = 4;

[[nodiscard]] std::expected<void, Error> CheckLockFormat(
    const toml::table& data, const std::filesystem::path& lock_file);

bool ValidLockChecksum(std::string_view text);

bool LockedSubdir(std::string_view text);

bool LowerHex64(std::string_view text);

}  // namespace crux::project::internal

#endif  // AGNI_SRC_PACKAGE_LOCK_FORMAT_H_
