#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <vector>

#include "analysis/ModuleAdmission.hpp"
#include "base/Cancellation.hpp"
#include "base/concurrency/WorkerLimits.hpp"
#include "base/concurrency/WorkerPool.hpp"
#include "base/FileMetadata.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "modules/ImportCandidates.hpp"
#include "modules/Candidate.hpp"
#include "modules/LoadObserver.hpp"
#include "modules/Loader.hpp"
#include "modules/SnapshotProvider.hpp"
#include "platform/Environment.hpp"
#include "platform/FileStat.hpp"
#include "platform/Files.hpp"
#include "source/BodySkips.hpp"
#include "source/ExportRoute.hpp"
#include "source/ModuleLookup.hpp"
#include "source/PackagePlan.hpp"
#include "source/SourceFile.hpp"
#include "source/SourceLimits.hpp"
#include "source/Span.hpp"
#include "support/StageTimer.hpp"
#include "syntax/Parser.hpp"
#include "syntax/Selection.hpp"

namespace Agni::ModulesInternal
{

auto ModuleLoader::Fetch(Fetched& fetched) const -> bool
{
    const auto& path = fetched.m_Candidate.m_Path;
    // Test hook (P2 b6): AGNI_INTERNAL_PREFETCH_FAULT=<file name> skips this
    // guess so test_prefetch_fault_refetches shows the walk asks the filesystem
    // itself.
    static const auto k_Fault = []
    {
        const auto k_Value = TryEnvironmentValue("AGNI_INTERNAL_PREFETCH_FAULT");
        return k_Value ? *k_Value : std::optional<std::string>{};
    }();
    if (k_Fault && path.filename().string() == *k_Fault)
    {
        return false;
    }
    if (m_Snapshots.k_Enabled)
    {
        Fs::path canonical;
        FileStatMeta snapStat{};
        if (m_Snapshots.Read(fetched.m_Candidate.m_IsStd, fetched.m_Candidate.m_Package, path,
                             {fetched.m_Source, fetched.m_Module, fetched.m_InactiveSpans, fetched.m_Fixups, snapStat,
                              fetched.m_SnapshotStale},
                             &canonical))
        {
            fetched.m_Exists = true;
            fetched.m_Regular = true;
            fetched.m_Canonical = canonical;
            fetched.m_Weak = std::move(canonical);
            if (const auto k_FoundSt = m_EntryStats.find(fetched.m_Candidate.m_Package);
                k_FoundSt != m_EntryStats.end() && (snapStat.m_FileIdLo != 0 || snapStat.m_FileIdHi != 0) &&
                (k_FoundSt->second.m_FileIdLo != 0 || k_FoundSt->second.m_FileIdHi != 0) &&
                (snapStat.m_Dev != k_FoundSt->second.m_Dev || snapStat.m_FileIdLo != k_FoundSt->second.m_FileIdLo ||
                 snapStat.m_FileIdHi != k_FoundSt->second.m_FileIdHi))
            {
                fetched.m_EntryEquivalent = false;
            }
            else if (const auto k_FoundId = m_EntryIdentities.find(fetched.m_Candidate.m_Package);
                     k_FoundId != m_EntryIdentities.end())
            {
                if (const auto k_Identity = GetFileIdentity(fetched.m_Canonical))
                {
                    fetched.m_EntryEquivalent = *k_Identity == k_FoundId->second;
                }
            }
            fetched.m_ReadStat = snapStat;
            fetched.m_FromSnapshot = true;
            fetched.m_Parsed = true;
            return true;
        }
    }
    const auto k_Status = Fs::status(path, fetched.m_ExistsError);
    fetched.m_Exists = Fs::exists(k_Status);
    if (Fs::status_known(k_Status))
    {
        fetched.m_ExistsError.clear(); // as Fs::exists(path, error): a missing file is no error
    }
    if (fetched.m_ExistsError || !fetched.m_Exists)
    {
        return true;
    }
    fetched.m_Regular = Fs::is_regular_file(k_Status);
    if (!fetched.m_Regular)
    {
        return true;
    }
    fetched.m_Canonical = Fs::canonical(path, fetched.m_CanonicalError);
    if (fetched.m_CanonicalError)
    {
        return true;
    }
    fetched.m_Weak = fetched.m_Canonical;
    if (const auto k_Found = m_EntryIdentities.find(fetched.m_Candidate.m_Package); k_Found != m_EntryIdentities.end())
    {
        if (const auto k_Identity = GetFileIdentity(fetched.m_Canonical))
        {
            fetched.m_EntryEquivalent = *k_Identity == k_Found->second;
        }
    }
    if (m_Snapshots.k_Enabled && !fetched.m_SnapshotStale)
    {
        FileStatMeta snapStat{};
        if (m_Snapshots.Read(fetched.m_Candidate.m_IsStd, fetched.m_Candidate.m_Package, fetched.m_Canonical,
                             {fetched.m_Source, fetched.m_Module, fetched.m_InactiveSpans, fetched.m_Fixups, snapStat,
                              fetched.m_SnapshotStale}))
        {
            fetched.m_ReadStat = snapStat;
            fetched.m_FromSnapshot = true;
            fetched.m_Parsed = true;
            return true;
        }
    }
    ModuleAstLookup cached;
    const bool k_SourceCached = m_Reuse.m_Lookup(fetched.m_Canonical, SourceSizeLimit(), cached);
    fetched.m_ReadStat = cached.m_Stat;
    if (k_SourceCached)
    {
        fetched.m_Source =
            std::make_unique<Source>(Source{fetched.m_Canonical.string(), std::move(cached.m_SourceText), {}});
        fetched.m_Source->m_LineStarts = std::move(cached.m_LineStarts);
        fetched.m_Source->m_IndexedSize = fetched.m_Source->m_Text.size();
    }
    else if (!cached.m_SourceText.empty())
    {
        fetched.m_Source =
            std::make_unique<Source>(Source{fetched.m_Canonical.string(), std::move(cached.m_SourceText), {}});
    }
    else
    {
        auto read = ReadBounded(fetched.m_Canonical, SourceSizeLimit());
        if (read.m_Status != BoundedRead::Status::Ok)
        {
            return true; // the walk reads it again and reports
        }
        fetched.m_Source = std::make_unique<Source>(Source{fetched.m_Canonical.string(), std::move(read.m_Text), {}});
    }
    bool astReused = false;
    const bool k_DeclOnly = k_DeclOnlyStd && fetched.m_Candidate.m_IsStd;
    std::vector<Span> usedSkips;
    const LanguageMode k_ExpectedMode = fetched.m_Candidate.m_IsStd ? LanguageMode::Beta2026 : k_LanguageMode;
    astReused = m_Reuse.m_Decode(k_BodySkips, fetched.m_Canonical, cached, *fetched.m_Source, fetched.m_Module);
    if (astReused && fetched.m_Module.m_LanguageMode != k_ExpectedMode)
    {
        fetched.m_Module = Module{};
        astReused = false;
    }
    if (!astReused)
    {
        if ((!k_SourceCached && !TryValidateSource(*fetched.m_Source)) ||
            !LexAndParse(*fetched.m_Source, fetched.m_Module, &usedSkips, k_DeclOnly, fetched.m_Candidate.m_IsStd))
        {
            fetched.m_Stopped = true;
        }
    }
    if (!k_DeclOnly && !astReused && !fetched.m_Stopped && cached.m_Stat)
    {
        m_Reuse.m_Store(fetched.m_Canonical, *cached.m_Stat, *fetched.m_Source, usedSkips, fetched.m_Module);
    }
    fetched.m_Parsed = true;
    return true;
}

void ModuleLoader::KeepFetched(Fetched& fetched)
{
    const auto& path = fetched.m_Candidate.m_Path;
    m_ExistsMemo.try_emplace(path, Answer<bool>{fetched.m_Exists, fetched.m_ExistsError});
    if (fetched.m_ExistsError || !fetched.m_Exists)
    {
        return;
    }
    m_RegularMemo.try_emplace(path, Answer<bool>{fetched.m_Regular, fetched.m_RegularError});
    if (fetched.m_RegularError || !fetched.m_Regular)
    {
        return;
    }
    m_CanonicalMemo.try_emplace(path, Answer<Fs::path>{fetched.m_Canonical, fetched.m_CanonicalError});
    if (fetched.m_CanonicalError)
    {
        return;
    }
    m_WeakMemo.try_emplace(fetched.m_Canonical, Answer<Fs::path>{fetched.m_Weak, fetched.m_WeakError});
    if (fetched.m_EntryEquivalent)
    {
        m_EquivalentMemo.try_emplace(
            {fetched.m_Canonical, m_SourcePlan->m_Packages.at(fetched.m_Candidate.m_Package).m_Entry},
            *fetched.m_EntryEquivalent);
    }
    if (fetched.m_SnapshotStale)
    {
        m_Snapshots.MarkStale();
    }
    if (!fetched.m_Parsed)
    {
        if (fetched.m_Source)
        {
            ReleaseSource(*fetched.m_Source); // the worker threw mid-parse
        }
        return;
    }
    if (m_Prefetched.contains(fetched.m_Source->m_Path))
    {
        ReleaseSource(*fetched.m_Source); // a second guess of one file (case variant)
        return;
    }
    auto key = fetched.m_Source->m_Path;
    m_Prefetched.emplace(std::move(key),
                         Parsed{std::move(fetched.m_Source), std::move(fetched.m_Module), fetched.m_ReadStat,
                                fetched.m_Stopped, fetched.m_FromSnapshot, std::move(fetched.m_InactiveSpans),
                                std::move(fetched.m_Fixups), fetched.m_FromSnapshot, fetched.m_Candidate.m_Package});
}

auto ModuleLoader::Prefetch() -> LoadOutcome
{
    if (k_Sources || k_Partial)
    {
        return LoadOutcome::Ok;
    }
    const size_t k_Workers = FrontendWorkers(SIZE_MAX);
    if (k_Workers <= 1)
    {
        return LoadOutcome::Ok;
    }
    const StageTimer k_Scope(m_Observer.Timings(), "load_modules.prefetch");
    // Initialize the shared standard root on the caller before spawning workers.
    const auto& standardRoot = StdRoot();
    if (m_SourcePlan)
    {
        for (const auto& [k_Id, k_Package] : m_SourcePlan->m_Packages)
        {
            std::error_code error;
            if (!k_Package.m_Entry.empty() && Fs::is_regular_file(k_Package.m_Entry, error))
            {
                if (const auto k_Identity = GetFileIdentity(k_Package.m_Entry))
                {
                    m_EntryIdentities.emplace(k_Id, *k_Identity);
                }
                if (const auto k_St = QueryFileStat(k_Package.m_Entry))
                {
                    m_EntryStats.emplace(k_Id, *k_St);
                }
            }
        }
    }
    static const auto k_Fault = []
    {
        const auto k_Value = TryEnvironmentValue("AGNI_INTERNAL_PREFETCH_FAULT");
        return k_Value ? *k_Value : std::optional<std::string>{};
    }();
    std::set<Fs::path> seen;
    std::set<Fs::path> fullWanted;
    std::unordered_map<std::string, std::set<std::string>> symbolWanted;
    std::set<Fs::path> missingDirs;
    std::vector<ModuleCandidate> wave;
    const auto k_DefinitelyAbsentByDir = [&](const Fs::path& candidatePath) -> bool
    {
        // Keep long/edge paths and fault-hooked filenames on the direct Fs::status
        // path so OS filename errors and AGNI_INTERNAL_PREFETCH_FAULT behave
        // identically.
        if (candidatePath.native().size() >= 240)
        {
            return false;
        }
        const Fs::path k_File = candidatePath.filename();
        if (k_File.empty() || k_File.native().size() >= 200)
        {
            return false;
        }
        if (k_Fault && k_File.string() == *k_Fault)
        {
            return false;
        }
        const Fs::path k_Parent = candidatePath.parent_path();
        if (k_Parent.empty())
        {
            return false;
        }
        if (missingDirs.contains(k_Parent))
        {
            return true;
        }
        auto [it, fresh] = m_Listings.try_emplace(k_Parent);
        Listing& listing = it->second;
        if (fresh)
        {
            std::error_code ec;
            Fs::directory_iterator dit(k_Parent, ec);
            if (ec)
            {
                std::error_code stEc;
                const auto k_St = Fs::status(k_Parent, stEc);
                if (Fs::status_known(k_St) && !Fs::exists(k_St))
                {
                    m_Listings.erase(it);
                    missingDirs.insert(k_Parent);
                    return true;
                }
                listing.m_Failed = true;
            }
            else
            {
                for (const Fs::directory_iterator k_End; !ec && dit != k_End; dit.increment(ec))
                {
                    listing.m_Names.insert(dit->path().filename());
                }
                listing.m_Failed = static_cast<bool>(ec);
            }
        }
        return !listing.m_Failed && !listing.m_Names.contains(k_File);
    };
    const auto k_EnqueueSnapshotDeps = [&](const Fs::path& seedPath, const std::string& package, bool isStdSeed)
    {
        if (m_Snapshots.k_Enabled)
        {
            m_Snapshots.EnqueueDependencies(seedPath, package, isStdSeed, seen, wave);
        }
    };
    const auto k_EnqueueCandidate = [&](ModuleCandidate cand, bool wantFull, std::string_view wantedSym)
    {
        const Fs::path k_CandPath = cand.m_Path;
        const std::string k_CandPkg = cand.m_Package;
        const bool k_CandStd = cand.m_IsStd;
        if (wantFull)
        {
            fullWanted.insert(k_CandPath);
        }
        else if (!wantedSym.empty())
        {
            symbolWanted[k_CandPath.string()].emplace(wantedSym);
        }
        if (seen.insert(k_CandPath).second)
        {
            wave.push_back(std::move(cand));
            if (wantFull)
            {
                k_EnqueueSnapshotDeps(k_CandPath, k_CandPkg, k_CandStd);
            }
        }
    };
    const auto k_QueueSingleImport = [&](const Import& import, const std::string& package, bool filterExports)
    {
        if (import.m_Path == Type::k_StringViewPath || import.m_Path == Type::k_CstrPath ||
            import.m_Path == Type::k_WstrPath)
        {
            return;
        }
        std::vector<ModuleCandidate> found;
        AppendImportCandidates(m_Root, standardRoot, m_SourcePlan, package, import.m_Path, found);
        for (auto& candidate : found)
        {
            k_EnqueueCandidate(std::move(candidate), true, {});
        }
        if (const auto k_Dot = import.m_Path.find_last_of('.'); k_Dot != std::string::npos)
        {
            const std::string k_ParentMod = import.m_Path.substr(0, k_Dot);
            const std::string k_SymName = import.m_Path.substr(k_Dot + 1);
            if (filterExports && m_Snapshots.k_HasStd && !standardRoot.empty() &&
                (k_ParentMod == "std" || k_ParentMod.starts_with("std.")))
            {
                if (const auto* route = m_Snapshots.FindRoute(k_ParentMod, k_SymName))
                {
                    std::vector<ModuleCandidate> routed;
                    AppendImportCandidates(m_Root, standardRoot, m_SourcePlan, package, route->m_TargetModule, routed);
                    for (auto& candidate : routed)
                    {
                        k_EnqueueCandidate(std::move(candidate), true, {});
                    }
                    return;
                }
            }
            std::vector<ModuleCandidate> parentCands;
            AppendImportCandidates(m_Root, standardRoot, m_SourcePlan, package, k_ParentMod, parentCands);
            for (auto& candidate : parentCands)
            {
                k_EnqueueCandidate(std::move(candidate), !filterExports,
                                   filterExports ? std::string_view(k_SymName) : std::string_view{});
            }
        }
    };
    const auto k_Queue = [&](const Module& module, const std::string& package, bool filterExports)
    {
        for (const auto& import : module.m_Imports)
        {
            k_QueueSingleImport(import, package, filterExports);
        }
    };
    const auto k_ModuleDeclaresSymbol = [](const Module& mod, const std::string& sym) -> bool
    {
        const auto k_Has = [&](const auto& decls)
        {
            return std::ranges::any_of(decls,
                                       [&](const auto& d)
                                       {
                                           return d.m_Name == sym;
                                       });
        };
        return k_Has(mod.m_Structures) || k_Has(mod.m_Enumerations) || k_Has(mod.m_Functions) ||
               k_Has(mod.m_Constants) || k_Has(mod.m_Aliases) || k_Has(mod.m_Interfaces) ||
               std::ranges::any_of(mod.m_Globals,
                                   [&](const auto& g)
                                   {
                                       return g.m_IsStatic && g.m_Name == sym;
                                   });
    };
    k_Queue(m_Program.m_Units[0]->m_Module, m_Program.m_Units[0]->m_PackageId, !m_Program.m_Units[0]->m_ShippedStd);
    while (!wave.empty())
    {
        if (PollCancellationNonThrowing())
        {
            return LoadOutcome::Cancelled;
        }
        std::vector<Fetched> fetched;
        fetched.reserve(wave.size());
        for (auto& cand : wave)
        {
            if (k_DefinitelyAbsentByDir(cand.m_Path))
            {
                m_ExistsMemo.try_emplace(cand.m_Path, Answer<bool>{false, {}});
                continue;
            }
            fetched.emplace_back();
            fetched.back().m_Candidate = std::move(cand);
        }
        wave.clear();
        if (fetched.empty())
        {
            continue;
        }
        // A task that returns false or fails leaves its guess unanswered, and
        // RunFrontendPool skips indexes after it: `answered` marks the guesses that
        // really finished, and KeepFetched() memoizes only those, so the walk asks
        // the filesystem about the rest.
        if (fetched.size() == 1)
        {
            fetched[0].m_Answered = Fetch(fetched[0]);
        }
        else
        {
            (void)RunFrontendPool(std::min(k_Workers, fetched.size()), fetched.size(),
                                  [&](size_t i)
                                  {
                                      fetched[i].m_Answered = Fetch(fetched[i]);
                                      return true;
                                  });
        }
        for (auto& item : fetched)
        {
            if (!item.m_Answered)
            {
                if (item.m_Source)
                {
                    ReleaseSource(*item.m_Source); // the worker threw mid-parse
                }
                continue;
            }
            if (item.m_Parsed && !item.m_Stopped)
            {
                if (fullWanted.contains(item.m_Candidate.m_Path))
                {
                    k_Queue(item.m_Module, item.m_Candidate.m_Package, !item.m_Candidate.m_IsStd);
                }
                else if (const auto k_It = symbolWanted.find(item.m_Candidate.m_Path.string());
                         k_It != symbolWanted.end())
                {
                    bool needFull = false;
                    for (const auto& sym : k_It->second)
                    {
                        if (k_ModuleDeclaresSymbol(item.m_Module, sym))
                        {
                            needFull = true;
                            break;
                        }
                    }
                    if (needFull)
                    {
                        fullWanted.insert(item.m_Candidate.m_Path);
                        k_EnqueueSnapshotDeps(item.m_Candidate.m_Path, item.m_Candidate.m_Package,
                                              item.m_Candidate.m_IsStd);
                        k_Queue(item.m_Module, item.m_Candidate.m_Package, !item.m_Candidate.m_IsStd);
                    }
                    else
                    {
                        for (const auto& sym : k_It->second)
                        {
                            for (const auto& imp : item.m_Module.m_Imports)
                            {
                                if (imp.m_PublicSymbol && imp.m_Alias == sym)
                                {
                                    k_QueueSingleImport(imp, item.m_Candidate.m_Package, true);
                                }
                            }
                        }
                    }
                }
            }
            KeepFetched(item);
        }
    }
    return LoadOutcome::Ok;
}

} // namespace Agni::ModulesInternal
