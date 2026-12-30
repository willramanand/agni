#pragma once

#include <filesystem>
#include <string>
#include <string_view>
#include <unordered_map>

#include "model/LanguageMode.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "Target.hpp"

namespace Agni
{

struct Source;
struct SourcePlan;
struct StdSnapshot;
struct PackageSnapshot;
struct BodySkips;

// Session overloads accept precomputed units and body selections.
auto LoadProgram(Source& entry, Module module, const std::filesystem::path& root, const SourcePlan* sourcePlan,
                 const struct BuildConfig& build, const BodySkips* skips, const StdSnapshot* stdSnapshot = nullptr,
                 bool declOnlyStd = false, LanguageMode languageMode = k_DefaultLanguageMode) -> Program;

auto LoadProgramWithPkgSnapshots(Source& entry, Module module, const std::filesystem::path& root,
                                 const SourcePlan* sourcePlan, const struct BuildConfig& build,
                                 const BodySkips* skips = nullptr, const StdSnapshot* stdSnapshot = nullptr,
                                 const std::unordered_map<std::string, const PackageSnapshot*>* pkgSnapshots = nullptr,
                                 const std::unordered_map<std::string, std::filesystem::path>* pkgRoots = nullptr,
                                 bool declOnlyStd = false, std::string_view rootPkgLabelOverride = {},
                                 LanguageMode languageMode = k_DefaultLanguageMode) -> Program;

// Internal frontend hooks for declaration-only loading.
auto LoadProgramDeclOnlyStd(Source& entry, Module module, const std::filesystem::path& root,
                            const SourcePlan* sourcePlan, const struct BuildConfig& build,
                            const BodySkips* skips = nullptr, const StdSnapshot* stdSnapshot = nullptr) -> Program;

} // namespace Agni
