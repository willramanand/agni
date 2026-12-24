#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <system_error>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "analysis/ModuleAdmission.hpp"
#include "base/FileMetadata.hpp"
#include "base/Hash.hpp"
#include "base/StringHash.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "modules/InputLog.hpp"
#include "modules/Loader.hpp"
#include "modules/PathScope.hpp"
#include "modules/SnapshotProvider.hpp"
#include "platform/FileStat.hpp"
#include "platform/Files.hpp"
#include "source/BodySkips.hpp"
#include "source/ExportRoute.hpp"
#include "source/FilesystemProbe.hpp"
#include "source/InputProbe.hpp"
#include "source/ModuleLookup.hpp"
#include "source/SourceFile.hpp"
#include "source/SourceLimits.hpp"
#include "source/Span.hpp"
#include "syntax/Parser.hpp"
#include "syntax/Selection.hpp"
#include "Target.hpp"

namespace Agni::ModulesInternal
{

auto ModuleLoader::PeekExportSummary(const Request& req, bool allowPackageEntry) -> const ModuleLoader::ExportSummary*
{
    if ((!allowPackageEntry && req.m_PackageEntry) || req.m_Path.empty())
    {
        return nullptr;
    }
    const std::string k_CacheKey =
        req.m_Key + "|" + req.m_PackageId + "|" + req.m_Path.string() + (allowPackageEntry ? "|entry" : "");
    if (const auto k_It = m_ExportSummaryCache.find(k_CacheKey); k_It != m_ExportSummaryCache.end())
    {
        return &k_It->second;
    }
    ExportSummary summary;
    summary.m_PackageId = req.m_PackageId;

    Fs::path path = req.m_Path;
    const auto* open = Overlay(path);
    bool regular = open != nullptr;
    std::error_code error;
    if (!regular)
    {
        regular = ProbePath(path, error);
        if (!error)
        {
            regular = regular && RegularOf(path, error);
        }
    }
    if (!error)
    {
        RecordProbe(m_Program.m_InputsLog, InputProbe::Kind::Regular, path, regular);
    }
    if (error || !regular)
    {
        return &m_ExportSummaryCache.emplace(k_CacheKey, std::move(summary)).first->second;
    }
    const auto k_RequestedPath = path;
    path = open && !Fs::exists(path, error) ? Fs::weakly_canonical(path, error) : CanonicalOf(path, error);
    if (error)
    {
        return &m_ExportSummaryCache.emplace(k_CacheKey, std::move(summary)).first->second;
    }
    RecordProbe(m_Program.m_InputsLog, InputProbe::Kind::Canonical, k_RequestedPath, ProbePathBytes(path));
    if (!WithinRoot(path, req.m_AllowedRoot))
    {
        return &m_ExportSummaryCache.emplace(k_CacheKey, std::move(summary)).first->second;
    }
    if (const auto* resolved = Overlay(path))
    {
        open = resolved;
    }
    summary.m_CanonicalPath = path;

    const Module* modPtr = nullptr;
    const Source* srcPtr = nullptr;
    std::optional<FileStatMeta> statMeta;
    const bool k_FromOverlay = (open != nullptr);
    std::unique_ptr<Source> overlaySrc;
    Module overlayMod;

    if (open)
    {
        if (open->size() > SourceSizeLimit())
        {
            return &m_ExportSummaryCache.emplace(k_CacheKey, std::move(summary)).first->second;
        }
        const bool k_DeclOnly = k_DeclOnlyStd && req.m_ShippedStd;
        overlaySrc = std::make_unique<Source>(Source{path.string(), *open, {}});
        std::vector<Span> usedSkips;
        const LanguageMode k_ExpectedMode = UnitLanguageMode(req.m_ShippedStd, req.m_PackageId);
        if (!TryValidateSource(*overlaySrc) ||
            !LexAndParse(*overlaySrc, overlayMod, &usedSkips, k_DeclOnly, k_ExpectedMode))
        {
            return &m_ExportSummaryCache.emplace(k_CacheKey, std::move(summary)).first->second;
        }
        if (!overlaySrc->m_Diagnostics.empty())
        {
            return &m_ExportSummaryCache.emplace(k_CacheKey, std::move(summary)).first->second;
        }
        std::optional<BuildConfig> packageBuild;
        std::vector<Span> inactive;
        if (!TrySelectTarget(*overlaySrc, overlayMod, m_Program.m_Build.ForPackage(req.m_PackageId, packageBuild),
                             inactive))
        {
            return &m_ExportSummaryCache.emplace(k_CacheKey, std::move(summary)).first->second;
        }
        srcPtr = overlaySrc.get();
        modPtr = &overlayMod;
    }
    else
    {
        const std::string k_Pkey = path.string();
        auto pIt = m_Prefetched.find(k_Pkey);
        if (pIt == m_Prefetched.end())
        {
            std::optional<Parsed> fresh;
            if (m_Snapshots.k_Enabled && m_Snapshots.CanRead(req.m_ShippedStd, req.m_PackageId))
            {
                std::unique_ptr<Source> snapSrc;
                Module snapMod;
                std::vector<Span> snapInactive;
                ModuleLinks snapFixups;
                FileStatMeta snapStat{};
                bool snapStale = false;
                if (m_Snapshots.Read(req.m_ShippedStd, req.m_PackageId, path,
                                     {snapSrc, snapMod, snapInactive, snapFixups, snapStat, snapStale}))
                {
                    fresh.emplace(Parsed{std::move(snapSrc), std::move(snapMod), snapStat, false, true,
                                         std::move(snapInactive), std::move(snapFixups), true, req.m_PackageId});
                }
                else if (snapStale)
                {
                    m_Snapshots.MarkStale();
                }
            }
            if (!fresh)
            {
                ModuleAstLookup cached;
                const bool k_SourceCached = m_Reuse.m_Lookup(path, SourceSizeLimit(), cached);
                BoundedRead read{BoundedRead::Status::Ok, {}};
                if (k_SourceCached || !cached.m_SourceText.empty())
                {
                    read = BoundedRead{BoundedRead::Status::Ok, std::move(cached.m_SourceText)};
                }
                else
                {
                    read = ReadBounded(path, SourceSizeLimit());
                }
                if (read.m_Status != BoundedRead::Status::Ok)
                {
                    return &m_ExportSummaryCache.emplace(k_CacheKey, std::move(summary)).first->second;
                }
                auto src = std::make_unique<Source>(Source{path.string(), std::move(read.m_Text), {}});
                if (k_SourceCached)
                {
                    src->m_LineStarts = std::move(cached.m_LineStarts);
                    src->m_IndexedSize = src->m_Text.size();
                }
                Module mod;
                bool stopped = false;
                const bool k_DeclOnly = k_DeclOnlyStd && req.m_ShippedStd;
                const LanguageMode k_ExpectedMode = UnitLanguageMode(req.m_ShippedStd, req.m_PackageId);
                bool astReused = m_Reuse.m_Decode(k_BodySkips, path, cached, *src, mod);
                if (astReused && mod.m_LanguageMode != k_ExpectedMode)
                {
                    mod = Module{};
                    astReused = false;
                }
                if (!astReused)
                {
                    if (!k_SourceCached && !TryValidateSource(*src))
                    {
                        stopped = true;
                    }
                    else
                    {
                        std::vector<Span> usedSkips;
                        if (!LexAndParse(*src, mod, &usedSkips, k_DeclOnly, k_ExpectedMode))
                        {
                            stopped = true;
                        }
                        else if (!k_DeclOnly && cached.m_Stat)
                        {
                            m_Reuse.m_Store(path, *cached.m_Stat, *src, usedSkips, mod);
                        }
                    }
                }
                fresh.emplace(Parsed{std::move(src), std::move(mod), cached.m_Stat, stopped, false, {}, {}, false, {}});
            }
            pIt = m_Prefetched.emplace(k_Pkey, std::move(*fresh)).first;
        }
        auto& parsed = pIt->second;
        if (parsed.m_Stopped || !parsed.m_Source->m_Diagnostics.empty())
        {
            return &m_ExportSummaryCache.emplace(k_CacheKey, std::move(summary)).first->second;
        }
        if (!parsed.m_TargetSelected || parsed.m_SelectedPackage != req.m_PackageId)
        {
            std::optional<BuildConfig> packageBuild;
            parsed.m_InactiveSpans.clear();
            if (!TrySelectTarget(*parsed.m_Source, parsed.m_Module,
                                 m_Program.m_Build.ForPackage(req.m_PackageId, packageBuild), parsed.m_InactiveSpans))
            {
                parsed.m_Stopped = true;
                return &m_ExportSummaryCache.emplace(k_CacheKey, std::move(summary)).first->second;
            }
            parsed.m_TargetSelected = true;
            parsed.m_SelectedPackage = req.m_PackageId;
        }
        srcPtr = parsed.m_Source.get();
        modPtr = &parsed.m_Module;
        statMeta = parsed.m_ReadStat;
    }

    const Module& mod = *modPtr;
    if (!req.m_ShippedStd && (mod.m_DeclaredStdRoot.m_End != 0 || !mod.m_StdOnly.empty()))
    {
        return &m_ExportSummaryCache.emplace(k_CacheKey, std::move(summary)).first->second;
    }
    const bool k_PkgSnapPrefixed = !req.m_ShippedStd && m_Snapshots.NamesPackage(req.m_PackageId) &&
                                   mod.m_Name == req.m_PackageId + '.' + req.m_LogicalName;
    if (!allowPackageEntry && mod.m_Name != req.m_LogicalName && !k_PkgSnapPrefixed)
    {
        return &m_ExportSummaryCache.emplace(k_CacheKey, std::move(summary)).first->second;
    }
    summary.m_ModuleName = k_PkgSnapPrefixed ? req.m_LogicalName : mod.m_Name;
    summary.m_HopSourceBytes = srcPtr->m_Text;
    const auto k_AddDecls = [&](const auto& decls)
    {
        for (const auto& d : decls)
        {
            summary.m_OwnDecls.insert(d.m_Name);
            if (d.m_PublicSymbol && !mod.IsPkgOnly(d.m_Name) && !mod.IsStdOnly(d.m_Name))
            {
                summary.m_PubOwnDecls.insert(d.m_Name);
            }
            if (mod.IsPkgOnly(d.m_Name))
            {
                summary.m_PkgOnlyDecls.insert(d.m_Name);
            }
        }
    };
    k_AddDecls(mod.m_Structures);
    k_AddDecls(mod.m_Enumerations);
    k_AddDecls(mod.m_Functions);
    for (const auto& d : mod.m_Functions)
    {
        if (!d.m_PublicSymbol)
        {
            continue;
        }
        if (mod.IsStdOnly(d.m_Name))
        {
            summary.m_StdOnlyFunctions.insert(d.m_Name);
        }
        else if (mod.IsPkgOnly(d.m_Name))
        {
            summary.m_PkgOnlyFunctions.insert(d.m_Name);
        }
        else
        {
            summary.m_PubOwnFunctions.insert(d.m_Name);
        }
    }
    k_AddDecls(mod.m_Constants);
    k_AddDecls(mod.m_Aliases);
    k_AddDecls(mod.m_Interfaces);
    for (const auto& g : mod.m_Globals)
    {
        if (g.m_IsStatic)
        {
            summary.m_OwnDecls.insert(g.m_Name);
            if (g.m_PublicSymbol && !mod.IsPkgOnly(g.m_Name) && !mod.IsStdOnly(g.m_Name))
            {
                summary.m_PubOwnDecls.insert(g.m_Name);
            }
        }
    }
    for (const auto& imp : mod.m_Imports)
    {
        if (imp.m_PublicSymbol)
        {
            if (!summary.m_PubReexports.emplace(imp.m_Alias, imp.m_Path).second)
            {
                return &m_ExportSummaryCache.emplace(k_CacheKey, std::move(summary)).first->second;
            }
        }
        else
        {
            summary.m_NonPubImports.insert(imp.m_Alias);
        }
    }
    for (const auto& conf : mod.m_Conformances)
    {
        summary.m_PubReexports.erase(conf.m_Target.m_Name.Str());
    }
    if (req.m_ShippedStd && !k_FromOverlay && !StdRoot().empty() && WithinRoot(path, StdRoot()))
    {
        const Fs::path k_Rel = path.lexically_relative(StdRoot());
        if (!k_Rel.empty() && *k_Rel.begin() != "..")
        {
            FileStatMeta st{};
            if (statMeta)
            {
                st = *statMeta;
            }
            else if (auto q = QueryFileStat(path))
            {
                st = *q;
            }
            if (st.m_Size == srcPtr->m_Text.size() && srcPtr->m_Text.size() <= std::numeric_limits<uint32_t>::max())
            {
                Hasher sh;
                sh.Update(srcPtr->m_Text);
                summary.m_HopMeta = ModuleExportHop{
                    mod.m_Name,
                    k_Rel.generic_string(),
                    sh.GetDigest(),
                    st,
                    static_cast<uint32_t>(srcPtr->m_Text.size()),
                    m_Snapshots.NowNs(),
                };
                summary.m_HasHopMeta = true;
            }
        }
    }
    summary.m_Usable = true;
    return &m_ExportSummaryCache.emplace(k_CacheKey, std::move(summary)).first->second;
}

void ModuleLoader::RecordBypassedHop(Unit& importer, const Fs::path& canonPath, std::string sourceBytes) const
{
    const std::string k_Pstr = canonPath.string();
    for (const auto& existing : importer.m_Embedded)
    {
        if (existing.m_Path == k_Pstr)
        {
            return;
        }
    }
    importer.m_Embedded.push_back({k_Pstr, std::move(sourceBytes)});
}

auto ModuleLoader::ResolveExportRoute(Unit& importer, const Request& startReq, const std::string& startSym,
                                      Request& outReq, std::string& outSym) -> bool
{
    if (importer.m_ShippedStd || startReq.m_PackageEntry || m_Names.contains(startReq.m_Key))
    {
        return false;
    }
    if (startReq.m_ShippedStd && m_Snapshots.k_HasStd && !k_Sources && !StdRoot().empty())
    {
        if (const auto* route = m_Snapshots.FindRoute(startReq.m_LogicalName, startSym))
        {
            const int64_t k_NowNs = m_Snapshots.NowNs();
            bool hopsFresh = !route->m_Hops.empty();
            std::vector<std::pair<Fs::path, std::string>> hopFiles;
            for (const auto& hop : route->m_Hops)
            {
                const Fs::path k_HopPath = StdRoot() / Fs::path(hop.m_RelPath);
                if (Overlay(k_HopPath))
                {
                    hopsFresh = false;
                    break;
                }
                if (!m_Snapshots.HopFresh(hop, k_HopPath, k_NowNs))
                {
                    hopsFresh = false;
                    break;
                }
                std::error_code ec;
                const Fs::path k_Canon = CanonicalOf(k_HopPath, ec);
                if (ec || !WithinRoot(k_Canon, StdRoot()))
                {
                    hopsFresh = false;
                    break;
                }
                const auto k_Read = ReadBounded(k_Canon, SourceSizeLimit());
                if (k_Read.m_Status != BoundedRead::Status::Ok)
                {
                    hopsFresh = false;
                    break;
                }
                RecordProbe(m_Program.m_InputsLog, InputProbe::Kind::Regular, k_HopPath, true);
                RecordProbe(m_Program.m_InputsLog, InputProbe::Kind::Canonical, k_HopPath, ProbePathBytes(k_Canon));
                hopFiles.emplace_back(k_Canon, k_Read.m_Text);
            }
            if (hopsFresh)
            {
                Request targetReq;
                if (BuildRequestIfValid(importer.m_PackageId, route->m_TargetModule, targetReq) &&
                    targetReq.m_ShippedStd)
                {
                    for (auto& [canon, bytes] : hopFiles)
                    {
                        RecordBypassedHop(importer, canon, std::move(bytes));
                    }
                    outReq = std::move(targetReq);
                    outSym = route->m_TargetSymbol;
                    m_DiscoveredExportRoutes.insert_or_assign({route->m_FromModule, route->m_SymbolName}, *route);
                    return true;
                }
            }
            else
            {
                m_Snapshots.MarkStale();
            }
        }
    }

    struct HopStep
    {
        std::string m_FromModule;
        std::string m_SymName;
        Fs::path m_CanonPath;
        std::string m_HopSourceBytes;
        ModuleExportHop m_HopMeta;
        bool m_HasHopMeta = false;
    };
    std::vector<HopStep> trace;
    std::unordered_set<std::string> visited;
    Request curReq = startReq;
    std::string curSym = startSym;
    for (size_t depth = 0; depth < k_ModuleExportHopLimit; ++depth)
    {
        const std::string k_VisitKey = curReq.m_Key + '\x1f' + curSym;
        if (!visited.insert(k_VisitKey).second)
        {
            return false;
        }
        if (depth > 0 && m_Names.contains(curReq.m_Key))
        {
            const size_t k_LoadedDep = m_Names.at(curReq.m_Key);
            if (m_Active.contains(k_LoadedDep))
            {
                return false;
            }
            const Unit& loadedUnit = *m_Program.m_Units[k_LoadedDep];
            if (loadedUnit.m_Module.IsPkgOnly(curSym))
            {
                return false;
            }
            const auto k_HasDecl = [&](const auto& decls)
            {
                return std::ranges::any_of(decls,
                                           [&](const auto& d)
                                           {
                                               return d.m_Name == curSym;
                                           });
            };
            const auto& m = loadedUnit.m_Module;
            const bool k_Declared = k_HasDecl(m.m_Structures) || k_HasDecl(m.m_Enumerations) ||
                                    k_HasDecl(m.m_Functions) || k_HasDecl(m.m_Constants) || k_HasDecl(m.m_Aliases) ||
                                    k_HasDecl(m.m_Interfaces) ||
                                    std::ranges::any_of(m.m_Globals,
                                                        [&](const auto& g)
                                                        {
                                                            return g.m_IsStatic && g.m_Name == curSym;
                                                        });
            if (!k_Declared)
            {
                return false;
            }
            for (const auto& step : trace)
            {
                RecordBypassedHop(importer, step.m_CanonPath, step.m_HopSourceBytes);
            }
            outReq = std::move(curReq);
            outSym = std::move(curSym);
            return true;
        }
        const ExportSummary* sum = PeekExportSummary(curReq);
        if (!sum || !sum->m_Usable)
        {
            return false;
        }
        if (sum->m_OwnDecls.contains(curSym))
        {
            if (depth == 0 || sum->m_PkgOnlyDecls.contains(curSym))
            {
                return false;
            }
            if (curReq.m_ShippedStd && !trace.empty() &&
                std::ranges::all_of(trace,
                                    [](const HopStep& s)
                                    {
                                        return s.m_HasHopMeta;
                                    }))
            {
                for (size_t i = 0; i < trace.size(); ++i)
                {
                    ModuleExportRoute route;
                    route.m_FromModule = trace[i].m_FromModule;
                    route.m_SymbolName = trace[i].m_SymName;
                    route.m_TargetModule = sum->m_ModuleName;
                    route.m_TargetSymbol = curSym;
                    for (size_t j = i; j < trace.size(); ++j)
                    {
                        route.m_Hops.push_back(trace[j].m_HopMeta);
                    }
                    m_DiscoveredExportRoutes.insert_or_assign({route.m_FromModule, route.m_SymbolName},
                                                              std::move(route));
                }
            }
            for (const auto& step : trace)
            {
                RecordBypassedHop(importer, step.m_CanonPath, step.m_HopSourceBytes);
            }
            outReq = std::move(curReq);
            outSym = std::move(curSym);
            return true;
        }
        if (sum->m_NonPubImports.contains(curSym))
        {
            return false;
        }
        const auto k_ReIt = sum->m_PubReexports.find(curSym);
        if (k_ReIt == sum->m_PubReexports.end())
        {
            return false;
        }
        const std::string& nextImportPath = k_ReIt->second;
        if (nextImportPath == Type::k_StringViewPath || nextImportPath == Type::k_CstrPath ||
            nextImportPath == Type::k_WstrPath)
        {
            return false;
        }
        Request wholeModCheck;
        if (!BuildRequestIfValid(sum->m_PackageId, nextImportPath, wholeModCheck))
        {
            return false;
        }
        std::error_code ec;
        if (m_Names.contains(wholeModCheck.m_Key) ||
            (!wholeModCheck.m_Path.empty() && ProbePath(wholeModCheck.m_Path, ec)) || ec)
        {
            // `pub import whole_module;` is invalid (E0110 module_reexport): fall
            // back so the normal loader emits that diagnostic from `cur_req`.
            return false;
        }
        const size_t k_Dot = nextImportPath.find_last_of('.');
        if (k_Dot == std::string::npos)
        {
            return false;
        }
        Request nextReq;
        if (!BuildRequestIfValid(sum->m_PackageId, nextImportPath.substr(0, k_Dot), nextReq))
        {
            return false;
        }
        trace.push_back({sum->m_ModuleName, curSym, sum->m_CanonicalPath, sum->m_HopSourceBytes, sum->m_HopMeta,
                         sum->m_HasHopMeta});
        curReq = std::move(nextReq);
        curSym = nextImportPath.substr(k_Dot + 1);
    }
    return false;
}

} // namespace Agni::ModulesInternal
