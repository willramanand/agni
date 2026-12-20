#ifndef AGNI_SRC_PACKAGE_C_SOURCE_LOCK_H_
#define AGNI_SRC_PACKAGE_C_SOURCE_LOCK_H_

#include <filesystem>
#include <vector>

#include "package/c_inputs.h"

namespace crux::project {

// VG G3a (PK.2): reads / records `[[c_source]]` rows in agni.lock
// (format_version 3).
std::vector<CSourceLock> ReadCSourceLock(const std::filesystem::path& root);
void RecordCSourceLock(const std::filesystem::path& root,
                       const std::vector<CSourceLock>& current, bool locked);

}  // namespace crux::project

#endif  // AGNI_SRC_PACKAGE_C_SOURCE_LOCK_H_
