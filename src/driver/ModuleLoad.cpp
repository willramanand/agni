#include "driver/ModuleLoad.hpp"

#include <algorithm>
#include <cstddef>
#include <iostream>
#include <string>
#include <utility>

#include "cache/snapshot/PackageStore.hpp"
#include "cache/snapshot/SnapshotStore.hpp"
#include "cache/StdlibCache.hpp"
#include "daemon/WarmProgram.hpp"
#include "diagnostics/Recovery.hpp"
#include "driver/FileExport.hpp"
#include "driver/FilePlan.hpp"
#include "driver/FileRequest.hpp"
#include "driver/FileSession.hpp"
#include "driver/ModuleSession.hpp"
#include "driver/SnapshotPlan.hpp"
#include "driver/WarmRecheck.hpp"
#include "model/BodySummaries.hpp"
#include "model/Declarations.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "Noop.hpp"
#include "Progress.hpp"
#include "source/SourceFile.hpp"
#include "StageTimer.hpp"
#include "syntax/Lexer.hpp"
#include "syntax/Parser.hpp"

namespace Agni
{
void AppendTestImports(const FilePlan& filePlan, Module& module)
{
    // L3: a root-package module nothing imports still has its tests run; the
    // entry gets a synthetic import of each (the editor workspace entry does the
    // same).
    for (std::size_t i = 0; i < filePlan.m_TestModules.size(); ++i)
    {
        Import import;
        import.m_Path = filePlan.m_TestModules[i];
        import.m_Alias = "__agni_t" + std::to_string(i);
        module.m_Imports.push_back(std::move(import));
    }
}
void ModuleLoad::Load(FileSession& session, const FilePlan& filePlan, Module& module, WarmRecheck& warm,
                      SnapshotPlan& snapshots, BodySummaries* summaries, Program& program, bool syntaxFailed)
{
    const auto& fileRequest = session.m_FileRequest;
    auto& source = session.m_Source;
    auto& timings = session.m_Timings;
    auto& models = session.m_Models;
    m_DeclOnlyStd = fileRequest.m_Command == "check" && !fileRequest.m_DocCheck && !fileRequest.m_DocCommand &&
                    !fileRequest.m_CheckConventions && !fileRequest.m_LintCheck && fileRequest.m_StdRoot.empty() &&
                    fileRequest.m_LayoutPath.empty() && fileRequest.m_PanicGate.m_Entries.empty() &&
                    fileRequest.m_PanicGate.m_AllowlistPath.empty();
    if (warm.m_Reused)
    {
        timings.m_Counters.m_DaemonProgramHit = 1;
        program = std::move(*warm.m_Cached->m_Program);
    }
    else
    {
        program = timings.Measure(
            "load_modules",
            [&]
            {
                if (models)
                {
                    return models->Load(source, std::move(module), fileRequest.m_ModuleRoot, filePlan.m_Build);
                }
                Program loaded = LoadProgramWithPkgSnapshots(
                    source, std::move(module), fileRequest.m_ModuleRoot,
                    filePlan.m_SourcePlan ? &*filePlan.m_SourcePlan : nullptr, filePlan.m_Build, summaries,
                    snapshots.m_StdSnapshot ? &*snapshots.m_StdSnapshot : nullptr,
                    snapshots.m_ActivePkgSnapshots.empty() ? nullptr : &snapshots.m_ActivePkgSnapshots,
                    snapshots.m_PkgRoots.empty() ? nullptr : &snapshots.m_PkgRoots, m_DeclOnlyStd, {},
                    fileRequest.m_LanguageMode);
                if (HasThreadBail())
                {
                    return loaded;
                }
                bool stdHydrateFailed = false;
                if (snapshots.m_StdSnapshot)
                {
                    const bool k_AnyAttempted =
                        std::ranges::any_of(loaded.m_Units,
                                            [](const auto& u)
                                            {
                                                return u && u->m_ShippedStd && u->m_SnapshotHydrated;
                                            });
                    {
                        const StageScope k_HydrateScope("load_modules.std_hydrate");
                        m_StdHydratedUnits = HydrateStdSnapshotProgram(loaded, *snapshots.m_StdSnapshot);
                    }
                    if (k_AnyAttempted && m_StdHydratedUnits == 0)
                    {
                        stdHydrateFailed = true;
                    }
                    else if (m_StdHydratedUnits > 0)
                    {
                        timings.m_Counters.m_StdSnapshotHit = 1;
                    }
                }
                bool pkgHydrateFailed = false;
                if (!stdHydrateFailed && !snapshots.m_ActivePkgSnapshots.empty())
                {
                    const StageScope k_HydrateScope("load_modules.pkg_hydrate");
                    for (const auto& depId : snapshots.m_PkgTopoOrder)
                    {
                        const auto k_Sit = snapshots.m_ActivePkgSnapshots.find(depId);
                        if (k_Sit == snapshots.m_ActivePkgSnapshots.end())
                        {
                            continue;
                        }
                        const bool k_AnyPkg = std::ranges::any_of(loaded.m_Units,
                                                                  [&](const auto& u)
                                                                  {
                                                                      return u && !u->m_ShippedStd &&
                                                                             u->m_PackageId == depId &&
                                                                             u->m_SnapshotHydrated;
                                                                  });
                        if (!k_AnyPkg)
                        {
                            continue;
                        }
                        const std::size_t k_HydratedN =
                            HydratePackageSnapshotProgram(loaded, *k_Sit->second, snapshots.m_PkgUpstreamStates, true);
                        if (k_HydratedN == 0)
                        {
                            pkgHydrateFailed = true;
                            break;
                        }
                        m_PkgHydratedUnits += k_HydratedN;
                    }
                }
                if (stdHydrateFailed || pkgHydrateFailed)
                {
                    if (summaries)
                    {
                        summaries->ClearSourceKeys();
                    }
                    if (stdHydrateFailed)
                    {
                        snapshots.m_StdSnapshot.reset();
                        m_StdHydratedUnits = 0;
                        timings.m_Counters.m_StdSnapshotHit = 0;
                    }
                    // Reset package hydration on fallback too so no unit retains unapplied
                    // fixups.
                    snapshots.m_ActivePkgSnapshots.clear();
                    m_PkgHydratedUnits = 0;
                    const auto k_FreshTokens = Lex(source);
                    if (HasThreadBail())
                    {
                        return loaded;
                    }
                    ParseOptions parseOptions;
                    parseOptions.m_LanguageMode = fileRequest.m_LanguageMode;
                    auto freshRoot = Parse(source, k_FreshTokens, parseOptions);
                    if (HasThreadBail())
                    {
                        return loaded;
                    }
                    AppendTestImports(filePlan, freshRoot);
                    loaded = LoadProgramWithPkgSnapshots(
                        source, std::move(freshRoot), fileRequest.m_ModuleRoot,
                        filePlan.m_SourcePlan ? &*filePlan.m_SourcePlan : nullptr, filePlan.m_Build, summaries,
                        snapshots.m_StdSnapshot ? &*snapshots.m_StdSnapshot : nullptr, nullptr, nullptr, m_DeclOnlyStd,
                        {}, fileRequest.m_LanguageMode);
                    if (HasThreadBail())
                    {
                        return loaded;
                    }
                    if (snapshots.m_StdSnapshot && !stdHydrateFailed)
                    {
                        m_StdHydratedUnits = HydrateStdSnapshotProgram(loaded, *snapshots.m_StdSnapshot);
                        if (m_StdHydratedUnits > 0)
                        {
                            timings.m_Counters.m_StdSnapshotHit = 1;
                        }
                    }
                }
                timings.m_Counters.m_PkgSnapshotHydratedModules = m_PkgHydratedUnits;
                return loaded;
            });
        if (HasThreadBail() || (models && !source.m_Diagnostics.empty()))
        {
            return;
        }
        if (fileRequest.m_ExplainCache && snapshots.m_StdSnapshotWant && snapshots.m_StdCache &&
            snapshots.m_StdCache->Enabled())
        {
            const Progress::Hold k_Quiet;
            if (m_StdHydratedUnits > 0)
            {
                std::cerr << "[cache] std snapshot hit: " << m_StdHydratedUnits << " stdlib units hydrated\n";
            }
            else
            {
                std::cerr << "[cache] std snapshot miss\n";
            }
        }
        if (summaries)
        {
            summaries->Begin(program);
            program.m_BodySummaries = summaries;
        }
        session.m_Checks[session.m_Active] = syntaxFailed ? "failed" : "passed";
    }
}
void ModuleLoad::ReloadFromSource(FileSession& session, const FilePlan& filePlan, SnapshotPlan& snapshots,
                                  BodySummaries* summaries, Program& program)
{
    const auto& fileRequest = session.m_FileRequest;
    auto& source = session.m_Source;
    auto& timings = session.m_Timings;
    source.m_Diagnostics.clear();
    source.m_Warnings.clear();
    m_StdHydratedUnits = 0;
    m_PkgHydratedUnits = 0;
    timings.m_Counters.m_PkgSnapshotHydratedModules = 0;
    timings.m_Counters.m_StdSnapshotHit = 0;
    snapshots.m_StdSnapshot.reset();
    snapshots.m_ActivePkgSnapshots.clear();
    if (summaries)
    {
        summaries->ClearSourceKeys();
    }
    ClearThreadBail();
    const auto k_FreshTokens = Lex(source);
    if (HasThreadBail())
    {
        return;
    }
    ParseOptions parseOptions;
    parseOptions.m_LanguageMode = fileRequest.m_LanguageMode;
    auto freshRoot = Parse(source, k_FreshTokens, parseOptions);
    if (HasThreadBail())
    {
        return;
    }
    AppendTestImports(filePlan, freshRoot);
    program = timings.Measure("load_modules",
                              [&]
                              {
                                  return LoadProgram(source, std::move(freshRoot), fileRequest.m_ModuleRoot,
                                                     filePlan.m_SourcePlan ? &*filePlan.m_SourcePlan : nullptr,
                                                     filePlan.m_Build, summaries, nullptr, m_DeclOnlyStd,
                                                     fileRequest.m_LanguageMode);
                              });
    if (HasThreadBail())
    {
        return;
    }
    if (summaries)
    {
        summaries->Begin(program);
        program.m_BodySummaries = summaries;
    }
    program.m_LibraryBuild = filePlan.m_Library;
}
} // namespace Agni
