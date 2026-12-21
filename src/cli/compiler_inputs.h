#ifndef AGNI_SRC_CLI_COMPILER_INPUTS_H_
#define AGNI_SRC_CLI_COMPILER_INPUTS_H_

#include <expected>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "package/Error.hpp"

namespace Agni::project {
struct Package;
}

namespace Agni::cli {
// Own one isolated command input until the compiler has consumed it.
class PlanFile {
 public:
  [[nodiscard]] static std::expected<PlanFile, project::Error> Create(
      const std::string& data);
  PlanFile(const PlanFile&) = delete;
  PlanFile& operator=(const PlanFile&) = delete;
  PlanFile(PlanFile&& other) noexcept;
  PlanFile& operator=(PlanFile&& other) noexcept;
  ~PlanFile();

  const std::filesystem::path& Path() const { return path_; }

 private:
  PlanFile(std::filesystem::path directory, std::filesystem::path path);

  std::filesystem::path directory_;
  std::filesystem::path path_;
};

// Preserve mtimes of unchanged generated C bindings and test bundles.
[[nodiscard]] std::expected<bool, project::Error> WriteGeneratedFileIfChanged(
    const std::filesystem::path& destination, std::string_view content);

[[nodiscard]] std::expected<std::vector<std::string>, project::Error>
TestModuleNames(const project::Package& package);

std::filesystem::path ResolveBuildRoot(
    const std::filesystem::path& root, const std::string& cli_build_dir,
    const std::optional<std::filesystem::path>& manifest_build_dir);
}  // namespace Agni::cli

#endif  // AGNI_SRC_CLI_COMPILER_INPUTS_H_
