#pragma once

#include <cstddef>
#include <filesystem>
#include <string_view>
#include <vector>

#include "base/FileMetadata.hpp"
#include "model/LanguageMode.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "source/ModuleLookup.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"
#include "Target.hpp"

namespace Agni
{

struct SnapshotProvider;
struct BodySkips;

struct LoadObserver;
struct SourcePlan;
struct SourceProvider;

// All callbacks can run on worker threads. A hit returns validated source,
// while a miss can still return bytes requiring source validation.
struct ModuleReuse
{
    bool (*m_Lookup)(const std::filesystem::path&, size_t, ModuleAstLookup&);
    bool (*m_Decode)(const BodySkips*, const std::filesystem::path&, const ModuleAstLookup&, const Source&, Module&);
    void (*m_Store)(const std::filesystem::path&, const FileStatMeta&, const Source&, const std::vector<Span>&,
                    const Module&);
};

// Borrowed through the synchronous walk, including its prefetch workers.
struct DiscoveryInputs
{
    const SourceProvider* m_Sources = nullptr;
    const BodySkips* m_Skips = nullptr;
    bool m_KeepPartial = false;
    bool m_DeclOnlyStd = false;
    LanguageMode m_LanguageMode = k_DefaultLanguageMode;
    std::string_view m_LabelOverride = {};
};

enum class LoadOutcome
{
    Ok,
    Stopped,
    Cancelled,
};

[[nodiscard]]
auto TryDiscoverModules(Source& entry, Module module, const std::filesystem::path& root, const SourcePlan* plan,
                        const BuildConfig& build, const ModuleReuse& reuse, LoadObserver& observer,
                        SnapshotProvider& snapshots, const DiscoveryInputs& inputs, Program& out) -> LoadOutcome;

auto DiscoverModules(Source& entry, Module module, const std::filesystem::path& root, const SourcePlan* plan,
                     const BuildConfig& build, const ModuleReuse& reuse, LoadObserver& observer,
                     SnapshotProvider& snapshots, const DiscoveryInputs& inputs) -> Program;

} // namespace Agni
