#ifndef AGNI_SRC_CLI_COMPILER_INPUTS_H_
#define AGNI_SRC_CLI_COMPILER_INPUTS_H_

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace crux::project {
struct Package;
}

namespace crux::cli {
// Own one isolated command input until the compiler has consumed it.
class PlanFile {
 public:
  explicit PlanFile(const std::string& data);
  PlanFile(const PlanFile&) = delete;
  PlanFile& operator=(const PlanFile&) = delete;
  ~PlanFile();

  const std::filesystem::path& Path() const { return path_; }

 private:
  std::filesystem::path directory_;
  std::filesystem::path path_;
};

// Preserve mtimes of unchanged generated C bindings and test bundles.
bool WriteGeneratedFileIfChanged(const std::filesystem::path& destination,
                                 std::string_view content);

std::vector<std::string> TestModuleNames(const project::Package& package);

std::filesystem::path ResolveBuildRoot(
    const std::filesystem::path& root, const std::string& cli_build_dir,
    const std::optional<std::filesystem::path>& manifest_build_dir);
}  // namespace crux::cli

#endif  // AGNI_SRC_CLI_COMPILER_INPUTS_H_
