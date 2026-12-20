#ifndef AGNI_SRC_PACKAGE_C_SOURCE_LOCK_H_
#define AGNI_SRC_PACKAGE_C_SOURCE_LOCK_H_

#include <expected>
#include <filesystem>
#include <vector>

#include "package/c_inputs.h"
#include "package/error.h"

namespace Agni::project {

// VG G3a (PK.2): reads / records `[[c_source]]` rows in agni.lock
// (format_version 3).
[[nodiscard]] std::expected<std::vector<CSourceLock>, Error> TryReadCSourceLock(
    const std::filesystem::path& root);
[[nodiscard]] std::expected<void, Error> TryRecordCSourceLock(
    const std::filesystem::path& root, const std::vector<CSourceLock>& current,
    bool locked);

}  // namespace Agni::project

#endif  // AGNI_SRC_PACKAGE_C_SOURCE_LOCK_H_
