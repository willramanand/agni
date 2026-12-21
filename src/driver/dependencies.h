#ifndef AGNI_SRC_DRIVER_DEPENDENCIES_H_
#define AGNI_SRC_DRIVER_DEPENDENCIES_H_

#include <expected>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#include "cache/InputManifest.hpp"
#include "source/InputProbe.hpp"

namespace Agni {
struct FileRequest;
struct Program;

// Deduplicate repeated queries from multiple importers, in first-seen order.
std::vector<InputProbe> UniqueInputProbes(const Program& program);

// Preserve first-seen order and include the selection file only for a
// model export. Generated notices are outputs of this invocation.
std::vector<std::string> CollectDependencies(
    const FileRequest& request, const Program& program, bool exporting,
    const std::vector<InputFile>& extra_files,
    const std::filesystem::path& runtime = {});

[[nodiscard]] std::expected<void, std::string> WriteDepfile(
    const FileRequest& request, std::string_view target,
    const std::vector<std::string>& deps);
}  // namespace Agni
#endif  // AGNI_SRC_DRIVER_DEPENDENCIES_H_
