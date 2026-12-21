#pragma once

#include <cstdint>
#include <expected>
#include <filesystem>
#include <string_view>

#include "package/Error.hpp"
#include "toml_include.hpp"

namespace Agni::Project::Internal
{

// H5.3a slice 2: agni.lock format 2 adds per-package `features`. VG G3a (PK.2):
// format 3 adds
// `[[c_source]]` pins & license metadata. G0.2: format 4 adds registry
// packages.
inline constexpr int64_t k_LockFormatVersion = 3;

inline constexpr int64_t k_LockRegistryFormatVersion = 4;

[[nodiscard]]
auto CheckLockFormat(const toml::table& data, const std::filesystem::path& lockFile) -> std::expected<void, Error>;

auto ValidLockChecksum(std::string_view text) -> bool;

auto LockedSubdir(std::string_view text) -> bool;

auto LowerHex64(std::string_view text) -> bool;

} // namespace Agni::Project::Internal
