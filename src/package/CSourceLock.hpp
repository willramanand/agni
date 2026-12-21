#pragma once

#include <expected>
#include <filesystem>
#include <vector>

#include "package/CInputs.hpp"
#include "package/Error.hpp"

namespace Agni::Project
{

// VG G3a (PK.2): reads / records `[[c_source]]` rows in agni.lock
// (format_version 3).
[[nodiscard]]
auto TryReadCSourceLock(const std::filesystem::path& root) -> std::expected<std::vector<CSourceLock>, Error>;
[[nodiscard]]
auto TryRecordCSourceLock(const std::filesystem::path& root, const std::vector<CSourceLock>& current, bool locked)
    -> std::expected<void, Error>;

} // namespace Agni::Project
