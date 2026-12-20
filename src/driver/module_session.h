#ifndef AGNI_SRC_DRIVER_MODULE_SESSION_H_
#define AGNI_SRC_DRIVER_MODULE_SESSION_H_

#include <filesystem>
#include <string>
#include <string_view>
#include <unordered_map>

#include "model/Module.hpp"
#include "model/Program.hpp"
#include "target.hpp"

namespace Agni {

struct Source;
struct SourcePlan;
struct StdSnapshot;
struct PackageSnapshot;
struct BodySkips;

// Session overloads accept precomputed units and body selections.
Program LoadProgram(Source& entry, Module module,
                    const std::filesystem::path& root,
                    const SourcePlan* source_plan, const BuildConfig& build,
                    const BodySkips* skips,
                    const StdSnapshot* std_snapshot = nullptr,
                    bool decl_only_std = false);

Program LoadProgramWithPkgSnapshots(
    Source& entry, Module module, const std::filesystem::path& root,
    const SourcePlan* source_plan, const BuildConfig& build,
    const BodySkips* skips = nullptr, const StdSnapshot* std_snapshot = nullptr,
    const std::unordered_map<std::string, const PackageSnapshot*>*
        pkg_snapshots = nullptr,
    const std::unordered_map<std::string, std::filesystem::path>* pkg_roots =
        nullptr,
    bool decl_only_std = false, std::string_view root_pkg_label_override = {});

// Internal frontend hooks for declaration-only loading.
Program LoadProgramDeclOnlyStd(Source& entry, Module module,
                               const std::filesystem::path& root,
                               const SourcePlan* source_plan,
                               const BuildConfig& build,
                               const BodySkips* skips = nullptr,
                               const StdSnapshot* std_snapshot = nullptr);

}  // namespace Agni

#endif  // AGNI_SRC_DRIVER_MODULE_SESSION_H_
