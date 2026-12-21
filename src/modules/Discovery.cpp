#include "modules/Discovery.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "base/Cancellation.hpp"
#include "diagnostics/Recovery.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"
#include "modules/LoadObserver.hpp"
#include "modules/InputLog.hpp"
#include "modules/Loader.hpp"
#include "modules/SnapshotProvider.hpp"
#include "modules/SourceProvider.hpp"
#include "source/BodySkips.hpp"
#include "source/FilesystemProbe.hpp"
#include "source/InputProbe.hpp"
#include "source/PackagePlan.hpp"
#include "source/ShippedStd.hpp"
#include "source/SourceFile.hpp"
#include "syntax/Parser.hpp"
#include "syntax/Selection.hpp"
#include "Target.hpp"

namespace Agni::ModulesInternal
{

ModuleLoader::~ModuleLoader()
{
    for (const auto& [k_Path, k_Parsed] : m_Prefetched)
    {
        ReleaseSource(*k_Parsed.m_Source);
    }
}

ModuleLoader::ModuleLoader(Source& entry, const Fs::path& root, const SourcePlan* plan, const BuildConfig& build,
                           const ModuleReuse& callbacks, LoadObserver& reports, SnapshotProvider& session,
                           const DiscoveryInputs& inputs)
    : m_Entry(entry), m_RootRaw(root), m_SourcePlan(plan), m_Reuse(callbacks), m_Observer(reports),
      k_Sources(inputs.m_Sources), k_BodySkips(inputs.m_Skips), m_Snapshots(session),
      k_DeclOnlyStd(inputs.m_DeclOnlyStd), k_LanguageMode(inputs.m_LanguageMode), k_Partial(inputs.m_KeepPartial)
{
    m_Program.m_Build = build;
    m_Program.m_Target = build.m_Target;
}

auto ModuleLoader::Init(Module module, std::string_view labelOverride) -> bool
{
    std::error_code rootEc;
    m_Root = Fs::canonical(m_RootRaw, rootEc);
    if (rootEc)
    {
        FailAndStop(m_Entry, "E0002", "cannot access module root '" + m_RootRaw.string() + "': " + rootEc.message(),
                    {0, 0});
        return false;
    }
    RecordProbe(m_Program.m_InputsLog, InputProbe::Kind::Canonical, m_RootRaw, ProbePathBytes(m_Root));
    auto unit = std::make_unique<Unit>();
    unit->m_Source = &m_Entry;
    unit->m_Module = std::move(module);
    std::optional<BuildConfig> packageBuild;
    if (!TrySelectTarget(m_Entry, unit->m_Module,
                         m_Program.m_Build.ForPackage(m_SourcePlan ? m_SourcePlan->m_EntryPackage : std::string_view{},
                                                      packageBuild),
                         unit->m_InactiveSpans))
    {
        return false;
    }
    unit->m_ShippedStd = ShippedStdEntry(unit->m_Module.m_Name);
    if (!TryRefuseStdOnly(*unit))
    {
        return false;
    }
    if (m_SourcePlan)
    {
        const auto& package = m_SourcePlan->m_Packages.at(m_SourcePlan->m_EntryPackage);
        if (package.m_Entry.empty() || !EntryFile(package.m_Entry) ||
            !EquivalentFiles(package.m_Entry, Fs::path(m_Entry.m_Path)))
        {
            FailAndStop(m_Entry, "E0005", "source input does not match the explicitly resolved entry package", {0, 0});
            return false;
        }
        unit->m_PackageId = m_SourcePlan->m_EntryPackage;
        unit->m_Module.m_Name = unit->m_PackageId + '.' + unit->m_Module.m_Name;
        m_Names[unit->m_PackageId + "#entry"] = 0;
    }
    m_Names[unit->m_Module.m_Name] = 0;
    m_Program.m_Units.push_back(std::move(unit));

    // Preserve admission before session initialization. No snapshot or worker
    // should see an entry that failed target selection or root validation.
    m_Snapshots.Start();
    m_RootPkgLabelOverride = std::string(labelOverride);
    return true;
}

auto ModuleLoader::RuntimePath(const Unit& unit) -> std::string
{
    Fs::path base = m_Root;
    std::string prefix;
    if (m_SourcePlan)
    {
        base = m_SourcePlan->m_Packages.at(unit.m_PackageId).m_SourceRoot;
        if (unit.m_PackageId != m_SourcePlan->m_EntryPackage)
        {
            prefix = m_SourcePlan->m_Packages.at(unit.m_PackageId).m_Label + '/';
        }
        else if (!m_RootPkgLabelOverride.empty())
        {
            prefix = m_RootPkgLabelOverride + '/';
        }
    }
    else if (!m_RootPkgLabelOverride.empty())
    {
        prefix = m_RootPkgLabelOverride + '/';
    }
    std::error_code error;
    const auto k_Path = WeaklyCanonicalPath(Fs::path(unit.m_Source->m_Path), error);
    Fs::path relative;
    if (!error)
    {
        relative = k_Path.lexically_relative(WeaklyCanonicalPath(base, error));
    }
    if (error || relative.empty() || *relative.begin() == "..")
    {
        relative = Fs::path(unit.m_Source->m_Path).filename();
    }
    return prefix + relative.generic_string();
}

void ModuleLoader::MergeDiagnostics(size_t entryStart)
{
    std::vector<std::pair<const Source*, size_t>> loaded;
    loaded.reserve(m_Program.m_Units.size());
    for (const auto& unit : m_Program.m_Units)
    {
        loaded.emplace_back(unit->m_Source, 0);
    }
    ::Agni::MergeDiagnostics(m_Entry, entryStart, loaded);
}

void ModuleLoader::CaptureStdOverlays()
{
    if (StdRoot().empty())
    {
        return;
    }
    for (const auto k_Module : k_SealedMethodModules)
    {
        if (std::ranges::any_of(m_Program.m_Units,
                                [&](const auto& unit)
                                {
                                    return unit->m_Module.m_Name == k_Module;
                                }))
        {
            continue;
        }
        std::string relative(k_Module);
        std::replace(relative.begin(), relative.end(), '.', '/');
        if (const auto* text = Overlay(StdRoot() / (relative + ".agni")))
        {
            m_Program.m_StdOverlays.emplace(k_Module, *text);
        }
    }
}

auto ModuleLoader::TryRun(Program& out) -> LoadOutcome
{
    const size_t k_EntryStart = m_Entry.m_Diagnostics.size();
    // Total unknown until the walk ends; the entry unit is loaded already.
    const LoadProgress k_Stage(m_Observer, m_Program.m_Units.size());
    LoadOutcome outcome = Prefetch();
    if (outcome == LoadOutcome::Ok)
    {
        outcome = VisitImports(0);
    }
    if (outcome == LoadOutcome::Cancelled)
    {
        return LoadOutcome::Cancelled;
    }
    if (outcome == LoadOutcome::Stopped)
    {
        CaptureStdOverlays();
        MergeDiagnostics(k_EntryStart);
        if (k_Partial)
        {
            out = std::move(m_Program);
            return LoadOutcome::Ok;
        }
        return LoadOutcome::Stopped;
    }
    for (const auto& unit : m_Program.m_Units)
    {
        unit->m_RuntimePath = RuntimePath(*unit);
    }
    CaptureStdOverlays();
    MergeDiagnostics(k_EntryStart);
    if (!k_Partial && m_Entry.m_Diagnostics.size() > k_EntryStart)
    {
        return LoadOutcome::Stopped;
    }
    m_Snapshots.Finish(m_Program, m_DiscoveredExportRoutes);
    out = std::move(m_Program);
    return LoadOutcome::Ok;
}

} // namespace Agni::ModulesInternal

namespace Agni
{
namespace Fs = std::filesystem;
auto TryDiscoverModules(Source& entry, Module module, const Fs::path& root, const SourcePlan* plan,
                        const BuildConfig& build, const ModuleReuse& reuse, LoadObserver& observer,
                        SnapshotProvider& snapshots, const DiscoveryInputs& inputs, Program& out) -> LoadOutcome
{
    ModulesInternal::ModuleLoader loader(entry, root, plan, build, reuse, observer, snapshots, inputs);
    if (!loader.Init(std::move(module), inputs.m_LabelOverride))
    {
        return LoadOutcome::Stopped;
    }
    return loader.TryRun(out);
}
auto DiscoverModules(Source& entry, Module module, const Fs::path& root, const SourcePlan* plan,
                     const BuildConfig& build, const ModuleReuse& reuse, LoadObserver& observer,
                     SnapshotProvider& snapshots, const DiscoveryInputs& inputs) -> Program
{
    Program out;
    const LoadOutcome k_Outcome =
        TryDiscoverModules(entry, std::move(module), root, plan, build, reuse, observer, snapshots, inputs, out);
    if (k_Outcome == LoadOutcome::Cancelled)
    {
        SetThreadBail(ThreadBailKind::Cancelled);
    }
    else if (k_Outcome == LoadOutcome::Stopped)
    {
        SetThreadBail(ThreadBailKind::Stop);
    }
    return out;
}

} // namespace Agni
