#ifndef AGNI_SRC_PACKAGE_DIAGNOSTIC_H_
#define AGNI_SRC_PACKAGE_DIAGNOSTIC_H_

#include <expected>
#include <string>
#include <string_view>

#include "package/error.h"

namespace crux::project::internal {

[[nodiscard]] std::unexpected<Error> PackageError(const std::string& code,
                                                  const std::string& message);

std::string ShownKey(std::string_view key);

[[nodiscard]] std::expected<void, Error> RequireDependencyAlias(
    const std::string& alias);

bool ValidLibraryDir(std::string_view text);

}  // namespace crux::project::internal

#endif  // AGNI_SRC_PACKAGE_DIAGNOSTIC_H_
