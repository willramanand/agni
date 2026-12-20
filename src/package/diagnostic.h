#ifndef AGNI_SRC_PACKAGE_DIAGNOSTIC_H_
#define AGNI_SRC_PACKAGE_DIAGNOSTIC_H_

#include <string>
#include <string_view>

namespace crux::project::internal {

[[noreturn]] void FailPackage(const std::string& code,
                              const std::string& message);

std::string ShownKey(std::string_view key);

void RequireDependencyAlias(const std::string& alias);

bool ValidLibraryDir(std::string_view text);

}  // namespace crux::project::internal

#endif  // AGNI_SRC_PACKAGE_DIAGNOSTIC_H_
