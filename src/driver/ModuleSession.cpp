#include "driver/ModuleSession.hpp"

#include <cstddef>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "base/FileMetadata.hpp"
#include "daemon/ModuleCache.hpp"
#include "driver/ModuleSnapshots.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "modules/Discovery.hpp"
#include "modules/Load.hpp"
#include "modules/LoadObserver.hpp"
#include "Progress.hpp"
#include "source/BodySkips.hpp"
#include "source/ModuleLookup.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"
#include "StageTimer.hpp"
#include "support/StageTimer.hpp"
#include "Target.hpp"

namespace Agni
{

namespace Fs = std::filesystem;
namespace
{
auto SameSkipSpans(const std::vector<Span>& a, const std::vector<Span>& b) noexcept -> bool
{
    if (a.size() != b.size())
    {
        return false;
    }
    for (size_t i = 0; i < a.size(); ++i)
    {
        if (a[i].m_Start != b[i].m_Start || a[i].m_End != b[i].m_End)
        {
            return false;
        }
    }
    return true;
}
auto TryReuseModuleAst(const BodySkips* bodySkips, const Fs::path& canonicalPath, const ModuleAstLookup& cached,
                       const Source& source, Module& module) -> bool
{
    if (!cached.m_SourceHit || !cached.m_AstHit || !cached.m_AstBytes)
    {
        return false;
    }
    const std::vector<Span> k_WantedSkips = bodySkips ? bodySkips->SkippedBodies(source) : std::vector<Span>{};
    if (!SameSkipSpans(cached.m_SkipSpans, k_WantedSkips))
    {
        DaemonNoteAstSkipMismatch(canonicalPath);
        return false;
    }
    return DaemonDecodeModuleAst(canonicalPath, *cached.m_AstBytes, source.m_Text.size(), module);
}

void StoreModuleAst(const Fs::path& path, const FileStatMeta& stat, const Source& source,
                    const std::vector<Span>& usedSkips, const Module& module)
{
    if (!DaemonAstFaultInjectionActive())
    {
        DaemonStoreModuleAst(path, stat, source, usedSkips, module);
    }
}

class SessionObserver final : public LoadObserver
{
public:
    void Begin(size_t loaded) override
    {
        m_Scope.emplace(Progress::Stage::Load, 0);
        Progress::ResetCounts(0, loaded);
    }
    void Advance(const std::string& path) override
    {
        Progress::Advance(&path);
    }
    void End() noexcept override
    {
        m_Scope.reset();
    }
    [[nodiscard]]
    auto Timings() const noexcept -> StageMap* override
    {
        return g_ActiveStages;
    }

private:
    std::optional<Progress::Scope> m_Scope;
};

constexpr ModuleReuse k_Reuse{DaemonLookupModuleAst, TryReuseModuleAst, StoreModuleAst};

} // namespace
auto LoadProgram(Source& entry, Module module, const Fs::path& root, const SourcePlan* sourcePlan,
                 const TargetDescription& target) -> Program
{
    return LoadProgram(entry, std::move(module), root, sourcePlan, BuildConfig{&target});
}
auto LoadProgram(Source& entry, Module module, const Fs::path& root, const SourcePlan* sourcePlan,
                 const BuildConfig& build) -> Program
{
    SessionObserver observer;
    SessionSnapshots snapshots(nullptr, nullptr, nullptr);
    return DiscoverModules(entry, std::move(module), root, sourcePlan, build, k_Reuse, observer, snapshots, {});
}
auto LoadProgram(Source& entry, Module module, const Fs::path& root, const SourcePlan* sourcePlan,
                 const BuildConfig& build, const BodySkips* skips, const StdSnapshot* stdSnapshot, bool declOnlyStd,
                 LanguageMode languageMode) -> Program
{
    SessionObserver observer;
    SessionSnapshots snapshots(stdSnapshot, nullptr, nullptr);
    return DiscoverModules(entry, std::move(module), root, sourcePlan, build, k_Reuse, observer, snapshots,
                           {.m_Skips = skips, .m_DeclOnlyStd = declOnlyStd, .m_LanguageMode = languageMode});
}
auto LoadProgramWithPkgSnapshots(Source& entry, Module module, const Fs::path& root, const SourcePlan* sourcePlan,
                                 const BuildConfig& build, const BodySkips* skips, const StdSnapshot* stdSnapshot,
                                 const std::unordered_map<std::string, const PackageSnapshot*>* pkgSnapshots,
                                 const std::unordered_map<std::string, Fs::path>* pkgRoots, bool declOnlyStd,
                                 std::string_view rootPkgLabelOverride, LanguageMode languageMode) -> Program
{
    SessionObserver observer;
    SessionSnapshots snapshots(stdSnapshot, pkgSnapshots, pkgRoots);
    return DiscoverModules(entry, std::move(module), root, sourcePlan, build, k_Reuse, observer, snapshots,
                           {.m_Skips = skips,
                            .m_DeclOnlyStd = declOnlyStd,
                            .m_LanguageMode = languageMode,
                            .m_LabelOverride = rootPkgLabelOverride});
}
auto LoadProgramDeclOnlyStd(Source& entry, Module module, const Fs::path& root, const SourcePlan* sourcePlan,
                            const BuildConfig& build, const BodySkips* skips, const StdSnapshot* stdSnapshot) -> Program
{
    return LoadProgram(entry, std::move(module), root, sourcePlan, build, skips, stdSnapshot, true);
}
auto LoadProgram(Source& entry, Module module, const Fs::path& root, const SourcePlan* sourcePlan,
                 const TargetDescription& target, const SourceProvider& sources) -> Program
{
    return LoadProgram(entry, std::move(module), root, sourcePlan, BuildConfig{&target}, sources);
}
auto LoadProgram(Source& entry, Module module, const Fs::path& root, const SourcePlan* sourcePlan,
                 const BuildConfig& build, const SourceProvider& sources) -> Program
{
    SessionObserver observer;
    SessionSnapshots snapshots(nullptr, nullptr, nullptr);
    return DiscoverModules(entry, std::move(module), root, sourcePlan, build, k_Reuse, observer, snapshots,
                           {.m_Sources = &sources});
}
auto LoadProgramPartial(Source& entry, Module module, const Fs::path& root, const SourcePlan* sourcePlan,
                        const TargetDescription& target, const SourceProvider& sources) -> Program
{
    return LoadProgramPartial(entry, std::move(module), root, sourcePlan, BuildConfig{&target}, sources);
}
auto LoadProgramPartial(Source& entry, Module module, const Fs::path& root, const SourcePlan* sourcePlan,
                        const BuildConfig& build, const SourceProvider& sources) -> Program
{
    SessionObserver observer;
    SessionSnapshots snapshots(nullptr, nullptr, nullptr);
    return DiscoverModules(entry, std::move(module), root, sourcePlan, build, k_Reuse, observer, snapshots,
                           {.m_Sources = &sources, .m_KeepPartial = true});
}

} // namespace Agni
