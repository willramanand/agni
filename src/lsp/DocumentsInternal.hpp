#pragma once

#include <filesystem>
#include <functional>
#include <string>
#include <vector>

#include "model/LanguageMode.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"

namespace Agni
{
struct BuildConfig;
struct Source;
struct SourcePlan;
struct SourceProvider;
} // namespace Agni

namespace Agni::Lsp
{

class Overlays;
struct ProjectContext;

// Parsed direct calls, before type checking. Used only after resolving
// the qualifier to an imported module.
auto DirectCallOffsets(const Module& module, const std::string& qualifiedName) -> std::vector<size_t>;
auto OverlayKeys(const Overlays& overlays) -> std::vector<std::string>;
auto ProjectIdentity(const ProjectContext& context) -> std::string;
auto RecheckHold(const std::filesystem::path& path, bool probing) -> std::function<void()>;
auto LoadProgramWithMode(Source& entry, Module module, const std::filesystem::path& root, const SourcePlan* sourcePlan,
                         const BuildConfig& build, const SourceProvider& sources, LanguageMode languageMode,
                         bool keepPartial) -> Program;

} // namespace Agni::Lsp
