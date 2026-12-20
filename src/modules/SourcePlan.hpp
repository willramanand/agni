#pragma once

#include <filesystem>
#include <memory>
#include <string>

#include "source/PackagePlan.hpp"

namespace Agni {

struct Source;
// Reads and resolves the plan at `path`; with `text`, parses those bytes as
// that file's (Agni's in-process no-op check, D70: the plan it would write,
// before writing it). Returns nullptr on failure with diagnostics recorded on
// `diagnostics`.
[[nodiscard]] std::unique_ptr<SourcePlan> try_read_source_plan(
    Source& diagnostics, const std::filesystem::path& path,
    const std::string* text = nullptr);
std::unique_ptr<SourcePlan> read_source_plan(Source& diagnostics,
                                             const std::filesystem::path& path,
                                             const std::string* text = nullptr);
// Clears a name / version outside the label form and sets each package's
// runtime path label: the name, `name@version` when names repeat, else the
// identity (read_source_plan, the editor).
void assign_package_labels(SourcePlan& plan);

}  // namespace Agni
