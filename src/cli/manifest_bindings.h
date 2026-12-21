#ifndef AGNI_SRC_CLI_MANIFEST_BINDINGS_H_
#define AGNI_SRC_CLI_MANIFEST_BINDINGS_H_

#include <expected>
#include <set>
#include <span>
#include <string>

#include "package/Error.hpp"

namespace Agni {
struct TargetDescription;
namespace Project {
struct CImport;
struct Package;
}  // namespace Project
}  // namespace Agni

namespace Agni::cli {
// Project bindings report progress on stderr so stdout remains available
// for the requested project report.
int RunProjectBinding(std::span<std::string> arguments);

struct ManifestBindings {
  const Project::Package& package;
  const TargetDescription& target;
  const std::set<std::string>& extra_known_names;

  [[nodiscard]] std::expected<void, Project::Error> Generate(
      bool locked, bool vendor, std::span<const Project::CImport> extra) const;
  [[nodiscard]] std::expected<void, Project::Error> CheckLock() const;
};
}  // namespace Agni::cli

#endif  // AGNI_SRC_CLI_MANIFEST_BINDINGS_H_
