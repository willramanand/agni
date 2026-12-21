#pragma once

#include <filesystem>

#include "model/Module.hpp"
#include "model/Program.hpp"
#include "Target.hpp"

namespace Agni
{

struct Source;
struct SourcePlan;
struct SourceProvider;
auto LoadProgram(Source& entry, Module module, const std::filesystem::path& root,
                 const SourcePlan* sourcePlan = nullptr, const TargetDescription& target = HostTarget()) -> Program;
// H5.1: as above, conditions evaluated against `build` (profile chain,
// features) too.
auto LoadProgram(Source& entry, Module module, const std::filesystem::path& root, const SourcePlan* sourcePlan,
                 const struct BuildConfig& build) -> Program;

auto LoadProgram(Source& entry, Module module, const std::filesystem::path& root, const SourcePlan* sourcePlan,
                 const TargetDescription& target, const SourceProvider& sources) -> Program;
auto LoadProgram(Source& entry, Module module, const std::filesystem::path& root, const SourcePlan* sourcePlan,
                 const struct BuildConfig& build, const SourceProvider& sources) -> Program;
// Editor workspace loads (history.md#editor-tooling-r3 R3c.3, D245):
// LoadProgram that keeps the program whatever failed. Each failed import
// leaves only its diagnostic (D201) and the modules that did load stay, so one
// broken module never empties a workspace index.
auto LoadProgramPartial(Source& entry, Module module, const std::filesystem::path& root, const SourcePlan* sourcePlan,
                        const TargetDescription& target, const SourceProvider& sources) -> Program;
auto LoadProgramPartial(Source& entry, Module module, const std::filesystem::path& root, const SourcePlan* sourcePlan,
                        const struct BuildConfig& build, const SourceProvider& sources) -> Program;

} // namespace Agni
