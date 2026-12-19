#ifndef AGNI_SRC_MODULES_LOAD_H_
#define AGNI_SRC_MODULES_LOAD_H_

#include <filesystem>

#include "model/module.h"
#include "model/program.h"
#include "target.hpp"

namespace crux {

struct Source;
struct SourcePlan;
struct SourceProvider;
struct StdSnapshot;
struct BodySkips;
Program load_program(Source& entry, Module module,
                     const std::filesystem::path& root,
                     const SourcePlan* source_plan = nullptr,
                     const TargetDescription& target = host_target());
// H5.1: as above, conditions evaluated against `build` (profile chain,
// features) too.
Program load_program(Source& entry, Module module,
                     const std::filesystem::path& root,
                     const SourcePlan* source_plan, const BuildConfig& build);

Program load_program(Source& entry, Module module,
                     const std::filesystem::path& root,
                     const SourcePlan* source_plan, const BuildConfig& build,
                     const BodySkips* skips,
                     const StdSnapshot* std_snapshot = nullptr,
                     bool decl_only_std = false);

Program load_program(Source& entry, Module module,
                     const std::filesystem::path& root,
                     const SourcePlan* source_plan,
                     const TargetDescription& target,
                     const SourceProvider& sources);
Program load_program(Source& entry, Module module,
                     const std::filesystem::path& root,
                     const SourcePlan* source_plan, const BuildConfig& build,
                     const SourceProvider& sources);
// Editor workspace loads (history.md#editor-tooling-r3 R3c.3, D245):
// load_program that keeps the program whatever failed. Each failed import
// leaves only its diagnostic (D201) and the modules that did load stay, so one
// broken module never empties a workspace index.
Program load_program_partial(Source& entry, Module module,
                             const std::filesystem::path& root,
                             const SourcePlan* source_plan,
                             const TargetDescription& target,
                             const SourceProvider& sources);
Program load_program_partial(Source& entry, Module module,
                             const std::filesystem::path& root,
                             const SourcePlan* source_plan,
                             const BuildConfig& build,
                             const SourceProvider& sources);

}  // namespace crux

#endif  // AGNI_SRC_MODULES_LOAD_H_
