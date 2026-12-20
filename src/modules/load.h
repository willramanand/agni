#ifndef AGNI_SRC_MODULES_LOAD_H_
#define AGNI_SRC_MODULES_LOAD_H_

#include <filesystem>

#include "model/module.h"
#include "model/program.h"
#include "target.hpp"

namespace Agni {

struct Source;
struct SourcePlan;
struct SourceProvider;
Program LoadProgram(Source& entry, Module module,
                    const std::filesystem::path& root,
                    const SourcePlan* source_plan = nullptr,
                    const TargetDescription& target = host_target());
// H5.1: as above, conditions evaluated against `build` (profile chain,
// features) too.
Program LoadProgram(Source& entry, Module module,
                    const std::filesystem::path& root,
                    const SourcePlan* source_plan, const BuildConfig& build);

Program LoadProgram(Source& entry, Module module,
                    const std::filesystem::path& root,
                    const SourcePlan* source_plan,
                    const TargetDescription& target,
                    const SourceProvider& sources);
Program LoadProgram(Source& entry, Module module,
                    const std::filesystem::path& root,
                    const SourcePlan* source_plan, const BuildConfig& build,
                    const SourceProvider& sources);
// Editor workspace loads (history.md#editor-tooling-r3 R3c.3, D245):
// LoadProgram that keeps the program whatever failed. Each failed import
// leaves only its diagnostic (D201) and the modules that did load stay, so one
// broken module never empties a workspace index.
Program LoadProgramPartial(Source& entry, Module module,
                           const std::filesystem::path& root,
                           const SourcePlan* source_plan,
                           const TargetDescription& target,
                           const SourceProvider& sources);
Program LoadProgramPartial(Source& entry, Module module,
                           const std::filesystem::path& root,
                           const SourcePlan* source_plan,
                           const BuildConfig& build,
                           const SourceProvider& sources);

}  // namespace Agni

#endif  // AGNI_SRC_MODULES_LOAD_H_
