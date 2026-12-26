#include "driver/SnapshotPlan.hpp"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <vector>

#include "analysis/PassReport.hpp"
#include "backend/IrFailure.hpp"
#include "base/Digest.hpp"
#include "base/FileMetadata.hpp"
#include "base/Hash.hpp"
#include "borrow/Check.hpp"
#include "cache/DigestBytes.hpp"
#include "cache/KeyFile.hpp"
#include "cache/snapshot/PackageStore.hpp"
#include "cache/snapshot/PackageSurface.hpp"
#include "cache/snapshot/References.hpp"
#include "cache/snapshot/SnapshotStore.hpp"
#include "cache/StdlibCache.hpp"
#include "cache/SurfaceDependencies.hpp"
#include "diagnostics/Recovery.hpp"
#include "driver/BuildIdentity.hpp"
#include "driver/FilePlan.hpp"
#include "driver/FileRequest.hpp"
#include "driver/ModuleSession.hpp"
#include "driver/NoopProbe.hpp"
#include "driver/PartitionStrategy.hpp"
#include "driver/PinningReport.hpp"
#include "model/Function.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/SurfaceHash.hpp"
#include "model/Unit.hpp"
#include "Noop.hpp"
#include "partition/CodegenUnits.hpp"
#include "platform/Environment.hpp"
#include "platform/Files.hpp"
#include "Progress.hpp"
#include "sema/CheckProgram.hpp"
#include "source/PackagePlan.hpp"
#include "source/ShippedStd.hpp"
#include "source/SourceFile.hpp"
#include "source/SourceLimits.hpp"
#include "source/Span.hpp"
#include "StageTimer.hpp"
#include "syntax/Lexer.hpp"
#include "syntax/Parser.hpp"
#include "Target.hpp"
#include "transform/AsyncTransform.hpp"

namespace Agni
{
namespace Fs = std::filesystem;
namespace
{
auto PackageSnapshotEnabled() -> bool
{
    if (const auto k_ValEnv = TryAgniEnv("PKG_SNAPSHOT"); k_ValEnv && *k_ValEnv)
    {
        std::string low = **k_ValEnv;
        for (char& c : low)
        {
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        }
        if (low == "off" || low == "0" || low == "false")
        {
            return false;
        }
    }
    return true;
}

auto PackageOrder(const SourcePlan& plan) -> std::vector<std::string>
{
    std::vector<std::string> order;
    std::unordered_map<std::string, std::uint8_t> state;
    auto dfs = [&](auto& self, const std::string& pkgId) -> void
    {
        if (pkgId == plan.m_EntryPackage || state[pkgId] != 0)
        {
            return;
        }
        const auto k_Pit = plan.m_Packages.find(pkgId);
        if (k_Pit == plan.m_Packages.end())
        {
            return;
        }
        state[pkgId] = 1;
        std::vector<std::string> depIds;
        depIds.reserve(k_Pit->second.m_Dependencies.size());
        for (const auto& [k_Alias, k_TargetId] : k_Pit->second.m_Dependencies)
        {
            depIds.push_back(k_TargetId);
        }
        std::sort(depIds.begin(), depIds.end());
        depIds.erase(std::unique(depIds.begin(), depIds.end()), depIds.end());
        for (const auto& depId : depIds)
        {
            self(self, depId);
        }
        state[pkgId] = 2;
        order.push_back(pkgId);
    };
    for (const auto& [k_PkgId, k_Pkg] : plan.m_Packages)
    {
        if (k_PkgId != plan.m_EntryPackage)
        {
            dfs(dfs, k_PkgId);
        }
    }
    return order;
}

auto BundleHasReplaceBit(const PackageSnapshot& snap, const Fs::path& canonRoot) -> bool
{
    for (std::size_t i = 0; i < snap.m_Bundle.m_Units.size(); ++i)
    {
        Source tmpSrc;
        Module tmpMod;
        std::vector<Span> tmpInactive;
        StdSnapshotUnitFixups tmpFixups;
        const Fs::path k_FullPath = canonRoot / Fs::path(snap.m_Bundle.m_Units[i].m_RelPath);
        if (!snap.m_Bundle.DecodeUnit(i, k_FullPath, tmpSrc, tmpMod, tmpInactive, tmpFixups))
        {
            continue;
        }
        for (const auto& f : tmpMod.m_Functions)
        {
            if (((f.m_PublicSymbol && !tmpMod.IsPkgOnly(f.m_Name)) || f.m_ConformanceStatement.has_value()) &&
                std::ranges::any_of(f.m_ReplacesParameters,
                                    [](bool b)
                                    {
                                        return b;
                                    }))
            {
                return true;
            }
        }
    }
    return false;
}

auto CommonPackageContext(const FileRequest& fileRequest, const FilePlan& filePlan, const BuildIdentity& buildIdentity,
                          const Fs::path& stdRootCanon) -> std::string
{
    const std::string k_StdRootStr = stdRootCanon.string();

    std::string commonPkgCtx = "agni-pkg-snapshot-2\n" + buildIdentity.m_CompilerIdentity + "\n" +
                               TargetDescriptionJson(*filePlan.m_Selected) + "\ncpu=" + filePlan.m_Build.m_ResolvedCpu +
                               "\nfeatures=" + filePlan.m_Build.m_ResolvedFeatures +
                               "\ntarget-config=" + TargetConfigKey(filePlan.m_Build) +
                               "\nconditions=" + BuildConditionsKey(filePlan.m_Build) +
                               "\nerror-limit=" + std::to_string(ErrorLimit()) + "\nprofiles=";
    for (const auto& p : filePlan.m_Build.m_Profiles)
    {
        commonPkgCtx += p;
        commonPkgCtx += ',';
    }
    commonPkgCtx += "\nunsafe=" + filePlan.m_UnsafeChecksKey + "\nrelease=" + (filePlan.m_Optimize ? "1" : "0") +
                    "\nopt=" + filePlan.m_Option +
                    "\nlang=" + std::string(LanguageModeName(fileRequest.m_LanguageMode)) +
                    "\nremap=" + std::to_string(filePlan.m_RemapText.size()) + ':' + filePlan.m_RemapText +
                    "\nborrow-work-scale=" + std::to_string(buildIdentity.m_Request.m_BorrowWorkScale) +
                    "\nstd_root=" + std::to_string(k_StdRootStr.size()) + ':' + k_StdRootStr;
    for (const auto* name : {"AGNI_INTERNAL_SOURCE_LIMIT", "AGNI_INTERNAL_METADATA_LIMIT", "AGNI_INTERNAL_EMBED_LIMIT",
                             "AGNI_INTERNAL_LINK_RSP_THRESHOLD", "AGNI_INTERNAL_MANIFEST_ENTRY_LIMIT",
                             "AGNI_INTERNAL_STACK_SIZE", "AGNI_INTERNAL_STACK_THREAD", "AGNI_INTERNAL_VENDOR_LINKS",
                             "AGNI_INTERNAL_VENDOR_ROOT", "AGNI_INTERNAL_BORROW_SMALL"})
    {
        const auto k_ValEnv = TryEnvironmentValue(name);
        const std::string k_Val = (k_ValEnv && *k_ValEnv) ? **k_ValEnv : std::string("\x01unset");
        commonPkgCtx += '\n' + std::to_string(k_Val.size()) + ':' + k_Val;
    }

    return commonPkgCtx;
}
auto PackageContext(const std::string& commonPkgCtx, std::string_view pkgId, const CompilerPackage& pkg) -> std::string
{
    std::string ctx = commonPkgCtx;
    ctx += "\npkg_id=";
    ctx += pkgId;
    ctx += "\npkg_features=";
    for (const auto& f : pkg.m_Features)
    {
        ctx += f;
        ctx += ',';
    }
    ctx += "\npkg_declared=";
    for (const auto& f : pkg.m_DeclaredFeatures)
    {
        ctx += f;
        ctx += ',';
    }
    ctx += "\npkg_deps=";
    for (const auto& [k_Alias, k_TargetId] : pkg.m_Dependencies)
    {
        ctx += k_Alias;
        ctx += '=';
        ctx += k_TargetId;
        ctx += ',';
    }
    return ctx;
}
} // namespace

auto StdSummaryContext(const FileRequest& fileRequest, const FilePlan& filePlan, const BuildIdentity& buildIdentity)
    -> std::string
{
    std::string ctx =
        "agni-std-summary-ctx-6\n" + buildIdentity.m_CompilerIdentity + "\nbackend=" + filePlan.m_BackendKey +
        "\nllvm=" + std::to_string(buildIdentity.m_LlvmIdentity.size()) + ':' + buildIdentity.m_LlvmIdentity + "\n" +
        TargetDescriptionJson(*filePlan.m_Selected) + "\ncpu=" + filePlan.m_Build.m_ResolvedCpu +
        "\nfeatures=" + filePlan.m_Build.m_ResolvedFeatures + "\ntarget-config=" + TargetConfigKey(filePlan.m_Build) +
        "\nconditions=" + BuildConditionsKey(filePlan.m_Build) + "\nerror-limit=" + std::to_string(ErrorLimit()) +
        "\ncommand=" + fileRequest.m_Command + (fileRequest.m_TestBuild ? " test" : "") +
        (fileRequest.m_BenchBuild ? " bench" : "") + "\nprofiles=";
    for (const auto& p : filePlan.m_Build.m_Profiles)
    {
        ctx += p;
        ctx += ',';
    }
    ctx += "\nsanitize=" + filePlan.m_SanitizeKey + "\nunsafe=" + filePlan.m_UnsafeChecksKey +
           "\nrelease=" + (filePlan.m_Optimize ? O2CgusName(GetO2Cgus()) : "0") + "\nopt=" + filePlan.m_Option +
           (filePlan.m_LtoKey.empty() ? std::string() : "\nlto=" + filePlan.m_LtoKey) +
           "\ndebug=" + filePlan.m_DebugName + "\nremap=" + std::to_string(filePlan.m_RemapText.size()) + ':' +
           filePlan.m_RemapText + "\ntrace=" + (fileRequest.m_TraceResources ? "1" : "0") +
           "\ninstances=" + (GetInstancePlacement() == InstancePlacement::Owned ? "owned" : "copies") +
           "\nborrow-work-scale=" + std::to_string(buildIdentity.m_Request.m_BorrowWorkScale);
    for (const auto* name : {"AGNI_INTERNAL_SOURCE_LIMIT", "AGNI_INTERNAL_METADATA_LIMIT", "AGNI_INTERNAL_EMBED_LIMIT",
                             "AGNI_INTERNAL_LINK_RSP_THRESHOLD", "AGNI_INTERNAL_MANIFEST_ENTRY_LIMIT",
                             "AGNI_INTERNAL_STACK_SIZE", "AGNI_INTERNAL_STACK_THREAD", "AGNI_INTERNAL_VENDOR_LINKS",
                             "AGNI_INTERNAL_VENDOR_ROOT", "AGNI_INTERNAL_BORROW_SMALL"})
    {
        const auto k_ValEnv = TryEnvironmentValue(name);
        const std::string k_Val = (k_ValEnv && *k_ValEnv) ? **k_ValEnv : std::string("\x01unset");
        ctx += '\n' + std::to_string(k_Val.size()) + ':' + k_Val;
    }
    return ctx;
}
void SnapshotPlan::EnsureStdCache(const FileRequest& fileRequest, const Digest& sec)
{
    if (!m_StdCache)
    {
        m_StdCache.emplace(ResolveStdlibCacheDir(fileRequest.m_NoIncremental, false), sec);
    }
}
SnapshotPlan::SnapshotPlan() : m_StdRootCanon(ShippedStdRoot())
{
}

auto SnapshotPlan::Load(const FileRequest& fileRequest, const FilePlan& filePlan, const BuildIdentity& buildIdentity,
                        NoopProbe& inputProbe, Timings& timings, SnapshotOptions options)
    -> std::expected<void, std::string>
{
    // Phase 8A: binary precompiled checked-stdlib snapshot (`std.agnimod`) inside
    // `AGNI_STD_CACHE` (eliminates redundant stdlib parse, check, and
    // borrow-check on cold and direct non-daemon builds).
    const bool k_StdEnabled = StdSnapshotEnabled();
    m_StdSnapshotWant = !options.m_Warm && k_StdEnabled && !fileRequest.m_NoIncremental && !options.m_Retry &&
                        !options.m_SyntaxFailed && options.m_Fault == IrFault::None &&
                        fileRequest.m_LayoutPath.empty() && !fileRequest.m_LintCheck && !fileRequest.m_DocCheck &&
                        !fileRequest.m_CheckConventions && !fileRequest.m_DocCommand && [&]
    {
        const auto k_Env = TryEnvironmentValue("AGNI_INTERNAL_BORROW_FACTS");
        return !k_Env || !*k_Env;
    }();
    if (!k_StdEnabled)
    {
        timings.RecordReason("snapshot_outcome", "disabled");
    }
    else if (!m_StdSnapshotWant || m_StdRootCanon.empty())
    {
        timings.RecordReason("snapshot_outcome", "ineligible");
    }
    if (m_StdSnapshotWant && !m_StdRootCanon.empty())
    {
        Digest sec;
        if (inputProbe.m_SecretValue)
        {
            sec = *inputProbe.m_SecretValue;
        }
        else
        {
            auto loaded = LoadOrCreateCacheSecret();
            if (!loaded)
            {
                return std::unexpected(loaded.error());
            }
            sec = *loaded;
        }
        inputProbe.m_SecretValue = sec;
        EnsureStdCache(fileRequest, sec);
        const std::string k_StdCtxStr = StdSummaryContext(fileRequest, filePlan, buildIdentity);
        m_StdCtxKey = StdlibCache::SummaryContextKey(sec, k_StdCtxStr);
        m_StdSnapCtxDigest = StdSnapshotContextDigest(k_StdCtxStr, m_StdRootCanon);
        // Key `.agnimod` filename by `std_snap_ctx_digest` (which binds
        // `std_root_canon`) so distinct worktrees sharing `AGNI_STD_CACHE` never
        // overwrite each other's snapshot.
        m_StdSnapKey = StdlibCache::SummaryContextKey(sec, CacheInternal::DigestBytes(m_StdSnapCtxDigest));
        if (m_StdCache && m_StdCache->Enabled())
        {
            // The main loader starts later. Include this lookup in its total too.
            const StageScope k_LoadScope("load_modules");
            timings.Measure("load_modules.std_snapshot",
                            [&]
                            {
                                m_StdSnapshot = m_StdCache->LoadSnapshot(m_StdSnapKey, m_StdSnapCtxDigest);
                            });
            timings.RecordReason("snapshot_outcome", m_StdSnapshot ? "std_hit" : "std_miss");
        }
        else
        {
            timings.RecordReason("snapshot_outcome", "disabled");
        }
    }
    // L4.9 Part 2: Per-package `.agnipkgmod` snapshot loading & pre-checking in
    // topological dependency DAG order under `<cache_root>/packages/`.
    std::unordered_map<std::string, Digest> pkgSurfaceKeys;
    const bool k_MultiPackage = filePlan.m_SourcePlan && filePlan.m_SourcePlan->m_Packages.size() > 1;
    const bool k_PkgEnabled = PackageSnapshotEnabled();
    const bool k_PkgSnapshotWant =
        k_MultiPackage && k_PkgEnabled && fileRequest.m_StdRoot.empty() && !m_StdRootCanon.empty() && !options.m_Warm &&
        !fileRequest.m_NoIncremental && !options.m_Retry && !options.m_SyntaxFailed &&
        options.m_Fault == IrFault::None && fileRequest.m_LayoutPath.empty() && !fileRequest.m_LintCheck &&
        !fileRequest.m_DocCheck && !fileRequest.m_CheckConventions && !fileRequest.m_DocCommand &&
        fileRequest.m_PanicGate.m_Entries.empty() && fileRequest.m_PanicGate.m_AllowlistPath.empty() &&
        fileRequest.m_TestModulesPath.empty() && [&]
    {
        const auto k_Env = TryEnvironmentValue("AGNI_INTERNAL_BORROW_FACTS");
        return !k_Env || !*k_Env;
    }();
    if (k_MultiPackage && !k_PkgEnabled)
    {
        timings.RecordReason("snapshot_outcome", "disabled");
    }
    else if (k_MultiPackage && !k_PkgSnapshotWant)
    {
        timings.RecordReason("snapshot_outcome", "ineligible");
    }
    if (k_PkgSnapshotWant)
    {
        const StageScope k_LoadScope("load_modules");
        std::optional<std::string> secretError;
        timings.Measure(
            "load_modules.pkg_snapshot",
            [&]
            {
                Digest sec;
                if (inputProbe.m_SecretValue)
                {
                    sec = *inputProbe.m_SecretValue;
                }
                else
                {
                    auto loaded = LoadOrCreateCacheSecret();
                    if (!loaded)
                    {
                        secretError = loaded.error();
                        return;
                    }
                    sec = *loaded;
                }
                inputProbe.m_SecretValue = sec;
                std::error_code pkgDirEc;
                const Fs::path k_PkgCacheDir = Fs::absolute(fileRequest.m_CacheRoot / "packages", pkgDirEc);
                if (pkgDirEc)
                {
                    return;
                }
                m_PkgTopoOrder = PackageOrder(*filePlan.m_SourcePlan);
                const std::int64_t k_NowNs = StdSnapshotNowNs();
                std::unordered_map<std::string, Digest> verifiedPackageStd;
                const auto k_CommonPkgCtx = CommonPackageContext(fileRequest, filePlan, buildIdentity, m_StdRootCanon);
                for (const auto& depId : m_PkgTopoOrder)
                {
                    const auto k_Pit = filePlan.m_SourcePlan->m_Packages.find(depId);
                    if (k_Pit == filePlan.m_SourcePlan->m_Packages.end() || k_Pit->second.m_Entry.empty())
                    {
                        continue;
                    }
                    const CompilerPackage& depPkg = k_Pit->second;
                    std::error_code rec;
                    const Fs::path k_DepCanonRoot = Fs::weakly_canonical(depPkg.m_Root, rec);
                    if (rec || k_DepCanonRoot.empty() || !Fs::is_directory(k_DepCanonRoot, rec))
                    {
                        continue;
                    }
                    m_PkgRoots[depId] = k_DepCanonRoot;

                    const std::string k_PkgCtx = PackageContext(k_CommonPkgCtx, depId, depPkg);
                    const Digest k_BaseCtxDigest = PackageSnapshotContextDigest(k_PkgCtx, depId, k_DepCanonRoot, {});
                    pkgSurfaceKeys[depId] = k_BaseCtxDigest;
                    const Digest k_SlotKey =
                        StdlibCache::SummaryContextKey(sec, CacheInternal::DigestBytes(k_BaseCtxDigest));
                    const std::string k_SlotFilename = ToHex(k_SlotKey) + ".agnipkgmod";
                    const Fs::path k_SlotPath = k_PkgCacheDir / k_SlotFilename;

                    bool hitOk = false;
                    if (auto snap = ReadPackageSnapshot(sec, depId, k_BaseCtxDigest, k_SlotPath);
                        snap && !snap->m_Bundle.m_Units.empty() &&
                        PackageSnapshotDepsMatch(snap->m_UpstreamDeps, m_PkgUpstreamStates) &&
                        PackageInputsFresh(*snap, m_StdRootCanon, k_DepCanonRoot, k_NowNs, verifiedPackageStd))
                    {
                        bool filesFresh = true;
                        for (const auto& uIdx : snap->m_Bundle.m_Units)
                        {
                            const Fs::path k_UPath = k_DepCanonRoot / Fs::path(uIdx.m_RelPath);
                            FileStatMeta dummy{};
                            if (!VerifyStdSnapshotUnitFresh(uIdx, k_UPath, k_NowNs, dummy))
                            {
                                filesFresh = false;
                                break;
                            }
                        }
                        if (filesFresh)
                        {
                            const bool k_RepBit = BundleHasReplaceBit(*snap, k_DepCanonRoot);
                            m_PkgUpstreamStates[depId] = {snap->m_PackageSurface, k_RepBit};
                            auto [it, _] = m_LoadedPkgSnapshots.insert_or_assign(depId, std::move(*snap));
                            m_ActivePkgSnapshots[depId] = &it->second;
                            ++timings.m_Counters.m_PkgSnapshotHits;
                            timings.RecordReason("snapshot_outcome", "pkg_hit");
                            hitOk = true;
                        }
                    }
                    if (hitOk)
                    {
                        continue;
                    }

                    ++timings.m_Counters.m_PkgSnapshotMisses;
                    timings.RecordReason("snapshot_outcome", "pkg_miss");
                    const Fs::path k_DepEntryCanon = Fs::weakly_canonical(depPkg.m_Entry, rec);
                    if (rec || k_DepEntryCanon.empty())
                    {
                        continue;
                    }
                    const auto k_DepRead = ReadBounded(k_DepEntryCanon, SourceSizeLimit());
                    if (k_DepRead.m_Status != BoundedRead::Status::Ok)
                    {
                        continue;
                    }

                    SourcePlan depPlan;
                    depPlan.m_EntryPackage = depId;
                    depPlan.m_Profiles = filePlan.m_SourcePlan->m_Profiles;
                    depPlan.m_Packages = filePlan.m_SourcePlan->m_Packages;

                    Source depSource{k_DepEntryCanon.string(), k_DepRead.m_Text, {}};
                    ClearThreadBail();
                    if (!depSource.TryValidate())
                    {
                        continue;
                    }
                    const auto k_DepTokens = Lex(depSource);
                    if (HasThreadBail() || !depSource.m_Diagnostics.empty())
                    {
                        ClearThreadBail();
                        continue;
                    }
                    ParseOptions parseOptions;
                    parseOptions.m_LanguageMode = fileRequest.m_LanguageMode;
                    auto depMod = Parse(depSource, k_DepTokens, parseOptions);
                    if (HasThreadBail() || !depSource.m_Diagnostics.empty())
                    {
                        ClearThreadBail();
                        continue;
                    }
                    Program depProgram = LoadProgramWithPkgSnapshots(
                        depSource, std::move(depMod), depPkg.m_SourceRoot, &depPlan, filePlan.m_Build, nullptr,
                        m_StdSnapshot ? &*m_StdSnapshot : nullptr, &m_ActivePkgSnapshots, &m_PkgRoots, false,
                        depPkg.m_Label, fileRequest.m_LanguageMode);
                    if (HasThreadBail() || !depSource.m_Diagnostics.empty())
                    {
                        ClearThreadBail();
                        continue;
                    }
                    bool depHydrateOk = true;
                    if (m_StdSnapshot)
                    {
                        const bool k_AnyStd =
                            std::ranges::any_of(depProgram.m_Units,
                                                [](const auto& u)
                                                {
                                                    return u && u->m_ShippedStd && u->m_SnapshotHydrated;
                                                });
                        const std::size_t k_StdH = HydrateStdSnapshotProgram(depProgram, *m_StdSnapshot);
                        if (k_AnyStd && k_StdH == 0)
                        {
                            depHydrateOk = false;
                        }
                    }
                    if (depHydrateOk)
                    {
                        for (const auto& upId : m_PkgTopoOrder)
                        {
                            if (upId == depId)
                            {
                                break;
                            }
                            const auto k_SnapIt = m_ActivePkgSnapshots.find(upId);
                            if (k_SnapIt == m_ActivePkgSnapshots.end())
                            {
                                continue;
                            }
                            const bool k_AnyUp = std::ranges::any_of(depProgram.m_Units,
                                                                     [&](const auto& u)
                                                                     {
                                                                         return u && !u->m_ShippedStd &&
                                                                                u->m_PackageId == upId &&
                                                                                u->m_SnapshotHydrated;
                                                                     });
                            if (k_AnyUp)
                            {
                                const std::size_t k_UpH = HydratePackageSnapshotProgram(depProgram, *k_SnapIt->second,
                                                                                        m_PkgUpstreamStates, true);
                                if (k_UpH == 0)
                                {
                                    depHydrateOk = false;
                                    break;
                                }
                            }
                        }
                    }
                    if (!depHydrateOk)
                    {
                        depSource.m_Diagnostics.clear();
                        depSource.m_Warnings.clear();
                        const auto k_FreshTokens = Lex(depSource);
                        if (HasThreadBail() || !depSource.m_Diagnostics.empty())
                        {
                            ClearThreadBail();
                            continue;
                        }
                        auto freshMod = Parse(depSource, k_FreshTokens, parseOptions);
                        if (HasThreadBail() || !depSource.m_Diagnostics.empty())
                        {
                            ClearThreadBail();
                            continue;
                        }
                        depProgram = LoadProgramWithPkgSnapshots(
                            depSource, std::move(freshMod), depPkg.m_SourceRoot, &depPlan, filePlan.m_Build, nullptr,
                            nullptr, nullptr, nullptr, false, depPkg.m_Label, fileRequest.m_LanguageMode);
                        if (HasThreadBail() || !depSource.m_Diagnostics.empty())
                        {
                            ClearThreadBail();
                            continue;
                        }
                    }
                    depProgram.m_LibraryBuild = true;
                    const auto k_Report = Progress::CurrentPassReport();
                    CheckPackageForSnapshot(depProgram, &k_Report);
                    if (HasThreadBail())
                    {
                        ClearThreadBail();
                        continue;
                    }
                    CheckBorrows(depProgram, timings.m_Counters.m_BorrowWork, false, nullptr, &k_Report);
                    if (HasThreadBail())
                    {
                        ClearThreadBail();
                        continue;
                    }
                    ReportPinning(depProgram, depSource, PinningFailure::Collect);
                    AsyncTransform(depProgram, false, k_Report.m_Work);
                    if (HasThreadBail())
                    {
                        ClearThreadBail();
                        continue;
                    }
                    bool depUnitsClean = depProgram.m_PhasesComplete && depProgram.m_BorrowsChecked &&
                                         depSource.m_Diagnostics.empty() && depSource.m_Warnings.empty();
                    for (const auto& u : depProgram.m_Units)
                    {
                        if (!u || !u->m_Source || !u->m_Source->m_Diagnostics.empty() ||
                            !u->m_Source->m_Warnings.empty())
                        {
                            depUnitsClean = false;
                            break;
                        }
                    }
                    if (!depUnitsClean)
                    {
                        continue;
                    }
                    // Opportunistically publish std.agnimod after checking the first leaf
                    // package so subsequent packages in the same build reuse stdlib
                    // instantly.
                    if (!m_StdSnapshot && m_StdSnapshotWant && !m_StdRootCanon.empty() && m_StdCache &&
                        m_StdCache->Enabled())
                    {
                        m_StdCache->PublishSnapshot(m_StdSnapKey, m_StdSnapCtxDigest, depProgram, m_StdRootCanon);
                        m_StdSnapshot = m_StdCache->LoadSnapshot(m_StdSnapKey, m_StdSnapCtxDigest);
                    }
                    const SplitSurfaceHash k_Surf = ComputePackageSplitSurface(depProgram, depId);
                    const bool k_RepBit = PackageHasReplaceBit(depProgram, depId);
                    const auto k_Deps =
                        ComputePackageSnapshotDeps(depProgram, depId, m_PkgUpstreamStates, pkgSurfaceKeys);
                    if (!k_Deps)
                    {
                        continue;
                    }
                    if (auto bytes = SerializePackageSnapshot(sec, k_BaseCtxDigest, depId, k_DepCanonRoot, k_Surf,
                                                              *k_Deps, depProgram))
                    {
                        timings.Measure("pkg_snapshot_write",
                                        [&]
                                        {
                                            return WritePackageSnapshot(k_PkgCacheDir, k_SlotFilename, *bytes);
                                        });
                        if (auto parsed = ParsePackageSnapshot(sec, depId, k_BaseCtxDigest, std::move(*bytes)))
                        {
                            m_PkgUpstreamStates[depId] = {k_Surf, k_RepBit};
                            auto [it, _] = m_LoadedPkgSnapshots.insert_or_assign(depId, std::move(*parsed));
                            m_ActivePkgSnapshots[depId] = &it->second;
                        }
                    }
                }
            });
        ClearThreadBail();
        if (secretError)
        {
            return std::unexpected(*secretError);
        }
    }
    return {};
}
} // namespace Agni
