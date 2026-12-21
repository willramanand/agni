#pragma once

#include <expected>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#include "cache/InputManifest.hpp"
#include "source/InputProbe.hpp"

namespace Agni
{
struct FileRequest;
struct Program;

// Deduplicate repeated queries from multiple importers, in first-seen order.
auto UniqueInputProbes(const Program& program) -> std::vector<InputProbe>;

// Preserve first-seen order and include the selection file only for a
// model export. Generated notices are outputs of this invocation.
auto CollectDependencies(const FileRequest& request, const Program& program, bool exporting,
                         const std::vector<InputFile>& extraFiles, const std::filesystem::path& runtime = {})
    -> std::vector<std::string>;

[[nodiscard]]
auto WriteDepfile(const FileRequest& request, std::string_view target, const std::vector<std::string>& deps)
    -> std::expected<void, std::string>;
} // namespace Agni
