#ifndef AGNI_SRC_DRIVER_DEPENDENCIES_H_
#define AGNI_SRC_DRIVER_DEPENDENCIES_H_

#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace crux {
struct FileRequest;
struct InputFile;
struct Program;

// Preserve first-seen order and include the selection file only for a
// model export. Generated notices are outputs of this invocation.
std::vector<std::string> CollectDependencies(
    const FileRequest& request, const Program& program, bool exporting,
    const std::vector<InputFile>& extra_files,
    const std::filesystem::path& runtime = {});

void WriteDepfile(const FileRequest& request, std::string_view target,
                  const std::vector<std::string>& deps);
}  // namespace crux
#endif  // AGNI_SRC_DRIVER_DEPENDENCIES_H_
