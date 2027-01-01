#include "driver/SnapshotPlan.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <unordered_set>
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
#include "cache/snapshot/PackageDag.hpp"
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

auto ResolvePackageLanguageMode(const CompilerPackage& pkg, LanguageMode fallback) -> LanguageMode
{
    if (!pkg.m_Language.empty())
    {
        if (const auto k_Mode = ParseLanguageMode(pkg.m_Language))
        {
            return *k_Mode;
        }
    }
    return fallback;
}

auto CommonPackageContext(const FileRequest& fileRequest, const FilePlan& filePlan, const BuildIdentity& buildIdentity,
                          const Fs::path& stdRootCanon) -> std::string
{
    const std::string k_StdRootStr = stdRootCanon.string();

    std::string commonPkgCtx = "agni-pkg-snapshot-3\n" + buildIdentity.m_CompilerIdentity + "\n" +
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
auto PackageContext(const std::string& commonPkgCtx, std::string_view pkgId, const CompilerPackage& pkg,
                    LanguageMode pkgLanguage) -> std::string
{
    std::string ctx = commonPkgCtx;
    ctx += "\npkg_id=";
    ctx += pkgId;
    ctx += "\npkg_lang=";
    ctx += LanguageModeName(pkgLanguage);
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
        ++timings.m_Snapshots.m_Disabled;
        timings.RecordReason("snapshot_outcome", "disabled");
    }
    else if (!m_StdSnapshotWant || m_StdRootCanon.empty())
    {
        ++timings.m_Snapshots.m_Ineligible;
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
            const auto k_LookupStart = std::chrono::steady_clock::now();
            timings.Measure("load_modules.std_snapshot",
                            [&]
                            {
                                m_StdSnapshot = m_StdCache->LoadSnapshot(m_StdSnapKey, m_StdSnapCtxDigest);
                            });
            timings.m_Snapshots.m_LookupMs +=
                std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - k_LookupStart).count();
            if (m_StdSnapshot)
            {
                ++timings.m_Snapshots.m_AcceptedStd;
                timings.m_Snapshots.m_BytesDecoded += static_cast<std::uint64_t>(m_StdSnapshot->RawView().size());
                timings.RecordReason("snapshot_outcome", "std_hit");
            }
            else
            {
                ++timings.m_Snapshots.m_Absent;
                timings.RecordReason("snapshot_outcome", "std_miss");
            }
        }
        else
        {
            ++timings.m_Snapshots.m_Disabled;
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
        options.m_Fault == IrFault::None && fileRequest.m_LayoutPath.empty() && !fileRequest.m_DocCheck &&
        !fileRequest.m_CheckConventions && !fileRequest.m_DocCommand && fileRequest.m_PanicGate.m_Entries.empty() &&
        fileRequest.m_PanicGate.m_AllowlistPath.empty() && [&]
    {
        const auto k_Env = TryEnvironmentValue("AGNI_INTERNAL_BORROW_FACTS");
        return !k_Env || !*k_Env;
    }();
    if (k_MultiPackage && !k_PkgEnabled)
    {
        ++timings.m_Snapshots.m_Disabled;
        timings.RecordReason("snapshot_outcome", "disabled");
    }
    else if (k_MultiPackage && !k_PkgSnapshotWant)
    {
        ++timings.m_Snapshots.m_Ineligible;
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
                m_PkgDag = BuildResolvedPackageDag(*filePlan.m_SourcePlan);
                m_PkgTopoOrder = m_PkgDag->m_TopoOrder;
                timings.m_Snapshots.m_DagPackages = static_cast<std::uint64_t>(m_PkgDag->m_TopoOrder.size());
                timings.m_Snapshots.m_DagLevels = static_cast<std::uint64_t>(m_PkgDag->m_Levels.size());
                const std::int64_t k_NowNs = StdSnapshotNowNs();
                std::unordered_map<std::string, Digest> verifiedPhysicalInputs;
                std::unordered_set<std::string> failedSnapshotPkgs;
                const auto k_CommonPkgCtx = CommonPackageContext(fileRequest, filePlan, buildIdentity, m_StdRootCanon);
                for (const auto& level : m_PkgDag->m_Levels)
                {
                    for (const auto& depId : level)
                    {
                        const auto k_Pit = filePlan.m_SourcePlan->m_Packages.find(depId);
                        const auto* depNode = m_PkgDag->FindNode(depId);
                        if (k_Pit == filePlan.m_SourcePlan->m_Packages.end() || k_Pit->second.m_Entry.empty() ||
                            !depNode || !depNode->m_RootValid || depNode->m_CanonicalRoot.empty())
                        {
                            failedSnapshotPkgs.insert(depId);
                            continue;
                        }
                        const CompilerPackage& depPkg = k_Pit->second;
                        const Fs::path& depCanonRoot = depNode->m_CanonicalRoot;
                        m_PkgRoots[depId] = depCanonRoot;

                        const LanguageMode k_DepLanguage =
                            ResolvePackageLanguageMode(depPkg, fileRequest.m_LanguageMode);
                        const std::string k_PkgCtx = PackageContext(k_CommonPkgCtx, depId, depPkg, k_DepLanguage);
                        const Digest k_BaseCtxDigest = PackageSnapshotContextDigest(k_PkgCtx, depId, depCanonRoot, {});
                        pkgSurfaceKeys[depId] = k_BaseCtxDigest;
                        const Digest k_SlotKey =
                            StdlibCache::SummaryContextKey(sec, CacheInternal::DigestBytes(k_BaseCtxDigest));
                        const std::string k_SlotFilename = ToHex(k_SlotKey) + ".agnipkgmod";
                        const Fs::path k_SlotPath = k_PkgCacheDir / k_SlotFilename;

                        const auto k_LookupStart = std::chrono::steady_clock::now();
                        auto readRes = ReadPackageSnapshotDetailed(sec, depId, k_BaseCtxDigest, k_SlotPath);
                        timings.m_Snapshots.m_LookupMs +=
                            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - k_LookupStart)
                                .count();
                        timings.m_Snapshots.m_BytesDecoded += static_cast<std::uint64_t>(readRes.m_BytesRead);

                        bool hitOk = false;
                        if (!readRes.m_Snapshot)
                        {
                            switch (readRes.m_Status)
                            {
                            case PackageSnapshotReadStatus::Absent:
                                ++timings.m_Snapshots.m_Absent;
                                timings.RecordReason("snapshot_outcome", "pkg_absent");
                                break;
                            case PackageSnapshotReadStatus::ContextMismatch:
                                ++timings.m_Snapshots.m_ContextMismatch;
                                timings.RecordReason("snapshot_outcome", "pkg_context_mismatch");
                                break;
                            case PackageSnapshotReadStatus::DeserializationError:
                            case PackageSnapshotReadStatus::IoError:
                            case PackageSnapshotReadStatus::Ok:
                                ++timings.m_Snapshots.m_DeserializationError;
                                timings.RecordReason("snapshot_outcome", "pkg_deser_error");
                                break;
                            }
                        }
                        else if (readRes.m_Snapshot->m_Bundle.m_Units.empty())
                        {
                            ++timings.m_Snapshots.m_DeserializationError;
                            timings.RecordReason("snapshot_outcome", "pkg_deser_error");
                        }
                        else if (!PackageSnapshotDepsMatch(readRes.m_Snapshot->m_UpstreamDeps, m_PkgUpstreamStates))
                        {
                            ++timings.m_Snapshots.m_UpstreamMismatch;
                            timings.RecordReason("snapshot_outcome", "pkg_upstream_mismatch");
                        }
                        else if (!PackageInputsFresh(*readRes.m_Snapshot, m_StdRootCanon, depCanonRoot, k_NowNs,
                                                     verifiedPhysicalInputs,
                                                     &timings.m_Snapshots.m_PhysicalValidationsReused, &m_PkgRoots))
                        {
                            ++timings.m_Snapshots.m_SourceMismatch;
                            timings.RecordReason("snapshot_outcome", "pkg_source_mismatch");
                        }
                        else
                        {
                            bool filesFresh = true;
                            std::uint64_t hitSourceBytes = 0;
                            for (const auto& uIdx : readRes.m_Snapshot->m_Bundle.m_Units)
                            {
                                const Fs::path k_UPath = depCanonRoot / Fs::path(uIdx.m_RelPath);
                                const std::string k_UnitPhysKey = k_UPath.generic_string();
                                if (const auto k_Vit = verifiedPhysicalInputs.find(k_UnitPhysKey);
                                    k_Vit != verifiedPhysicalInputs.end())
                                {
                                    if (!DigestEqual(k_Vit->second, uIdx.m_SourceBlake3))
                                    {
                                        filesFresh = false;
                                        break;
                                    }
                                    ++timings.m_Snapshots.m_PhysicalValidationsReused;
                                    hitSourceBytes += uIdx.m_SourceSize;
                                    continue;
                                }
                                FileStatMeta dummy{};
                                if (!VerifyStdSnapshotUnitFresh(uIdx, k_UPath, k_NowNs, dummy))
                                {
                                    filesFresh = false;
                                    break;
                                }
                                verifiedPhysicalInputs.emplace(k_UnitPhysKey, uIdx.m_SourceBlake3);
                                hitSourceBytes += uIdx.m_SourceSize;
                            }
                            if (!filesFresh)
                            {
                                ++timings.m_Snapshots.m_SourceMismatch;
                                timings.RecordReason("snapshot_outcome", "pkg_source_mismatch");
                            }
                            else
                            {
                                bool repBit = false;
                                if (readRes.m_Snapshot->m_HasReplaceBit.has_value())
                                {
                                    repBit = *readRes.m_Snapshot->m_HasReplaceBit;
                                    ++timings.m_Snapshots.m_ReplaceBitAstDecodesAvoided;
                                }
                                else
                                {
                                    repBit = BundleHasReplaceBit(*readRes.m_Snapshot, depCanonRoot);
                                }
                                m_PkgUpstreamStates[depId] = {readRes.m_Snapshot->m_PackageSurface, repBit};
                                auto [it, _] =
                                    m_LoadedPkgSnapshots.insert_or_assign(depId, std::move(*readRes.m_Snapshot));
                                m_ActivePkgSnapshots[depId] = &it->second;
                                timings.m_Snapshots.m_SourceBytes += hitSourceBytes;
                                ++timings.m_Snapshots.m_AcceptedPkg;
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
                        bool upstreamUnpublished = false;
                        for (const auto& upId : depNode->m_DirectUpstreams)
                        {
                            if (failedSnapshotPkgs.contains(upId))
                            {
                                upstreamUnpublished = true;
                                break;
                            }
                        }
                        if (upstreamUnpublished)
                        {
                            timings.RecordReason("snapshot_outcome", "pkg_upstream_unpub");
                            failedSnapshotPkgs.insert(depId);
                            continue;
                        }
                        struct FallbackTimer
                        {
                            double& m_Target;
                            std::chrono::steady_clock::time_point m_Start = std::chrono::steady_clock::now();
                            bool m_Active = true;
                            explicit FallbackTimer(double& target) : m_Target(target)
                            {
                            }
                            FallbackTimer(const FallbackTimer&) = delete;
                            auto operator=(const FallbackTimer&) -> FallbackTimer& = delete;
                            void Finish()
                            {
                                if (m_Active)
                                {
                                    m_Active = false;
                                    m_Target += std::chrono::duration<double, std::milli>(
                                                    std::chrono::steady_clock::now() - m_Start)
                                                    .count();
                                }
                            }
                            ~FallbackTimer()
                            {
                                Finish();
                            }
                        };
                        FallbackTimer fallbackTimer(timings.m_Snapshots.m_FallbackMs);

                        const Fs::path& depEntryCanon = depNode->m_EntryPath;
                        if (depEntryCanon.empty())
                        {
                            failedSnapshotPkgs.insert(depId);
                            continue;
                        }
                        const auto k_DepRead = ReadBounded(depEntryCanon, SourceSizeLimit());
                        if (k_DepRead.m_Status != BoundedRead::Status::Ok)
                        {
                            failedSnapshotPkgs.insert(depId);
                            continue;
                        }

                        SourcePlan depPlan;
                        depPlan.m_EntryPackage = depId;
                        depPlan.m_Profiles = filePlan.m_SourcePlan->m_Profiles;
                        depPlan.m_Packages = filePlan.m_SourcePlan->m_Packages;

                        Source depSource{depEntryCanon.string(), k_DepRead.m_Text, {}};
                        ClearThreadBail();
                        if (!depSource.TryValidate())
                        {
                            failedSnapshotPkgs.insert(depId);
                            continue;
                        }
                        const auto k_DepTokens = Lex(depSource);
                        if (HasThreadBail() || !depSource.m_Diagnostics.empty())
                        {
                            ClearThreadBail();
                            failedSnapshotPkgs.insert(depId);
                            continue;
                        }
                        ParseOptions parseOptions;
                        parseOptions.m_LanguageMode = k_DepLanguage;
                        auto depMod = Parse(depSource, k_DepTokens, parseOptions);
                        if (HasThreadBail() || !depSource.m_Diagnostics.empty())
                        {
                            ClearThreadBail();
                            failedSnapshotPkgs.insert(depId);
                            continue;
                        }
                        BuildConfig depBuild = filePlan.m_Build;
                        depBuild.m_TestBuild = false;
                        Program depProgram = LoadProgramWithPkgSnapshots(
                            depSource, std::move(depMod), depPkg.m_SourceRoot, &depPlan, depBuild, nullptr,
                            m_StdSnapshot ? &*m_StdSnapshot : nullptr, &m_ActivePkgSnapshots, &m_PkgRoots, false,
                            depPkg.m_Label, fileRequest.m_LanguageMode);
                        if (HasThreadBail() || !depSource.m_Diagnostics.empty())
                        {
                            ClearThreadBail();
                            failedSnapshotPkgs.insert(depId);
                            continue;
                        }
                        bool hasIneligibleSyntax = false;
                        for (const auto& u : depProgram.m_Units)
                        {
                            if (u && !u->m_ShippedStd && u->m_PackageId == depId &&
                                (!u->m_Module.m_Embeds.empty() || !u->m_Module.m_ConditionBlocks.empty()))
                            {
                                hasIneligibleSyntax = true;
                                break;
                            }
                        }
                        if (hasIneligibleSyntax)
                        {
                            ++timings.m_Snapshots.m_Ineligible;
                            timings.RecordReason("snapshot_outcome", "pkg_ineligible_embeds_or_cfg");
                            failedSnapshotPkgs.insert(depId);
                            continue;
                        }
                        const auto k_DepUnitIdx = PackageUnitIndex::Build(depProgram);
                        bool depHydrateOk = true;
                        if (m_StdSnapshot)
                        {
                            const bool k_AnyStd = k_DepUnitIdx.HydratedStdCount() > 0;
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
                                if (k_DepUnitIdx.HasHydratedUnits(upId))
                                {
                                    const std::size_t k_UpH = HydratePackageSnapshotProgram(
                                        depProgram, *k_SnapIt->second, m_PkgUpstreamStates, true);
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
                            ++timings.m_Snapshots.m_HydrateFailed;
                            timings.RecordReason("snapshot_outcome", "pkg_hydrate_failed");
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
                                depSource, std::move(freshMod), depPkg.m_SourceRoot, &depPlan, depBuild, nullptr,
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
                        bool depMissingSource = false;
                        bool depHasDiagnostics = !depSource.m_Diagnostics.empty();
                        bool depHasWarnings = !depSource.m_Warnings.empty();
                        for (const auto& u : depProgram.m_Units)
                        {
                            if (!u || !u->m_Source)
                            {
                                depMissingSource = true;
                                continue;
                            }
                            if (!u->m_Source->m_Diagnostics.empty())
                            {
                                depHasDiagnostics = true;
                            }
                            if (!u->m_Source->m_Warnings.empty())
                            {
                                depHasWarnings = true;
                            }
                        }
                        const bool k_DepUnitsClean = depProgram.m_PhasesComplete && depProgram.m_BorrowsChecked &&
                                                     !depMissingSource && !depHasDiagnostics && !depHasWarnings;
                        if (!k_DepUnitsClean)
                        {
                            if (depProgram.m_PhasesComplete && depProgram.m_BorrowsChecked && !depMissingSource &&
                                !depHasDiagnostics && depHasWarnings)
                            {
                                ++timings.m_Snapshots.m_Warnings;
                                timings.RecordReason("snapshot_outcome", "pkg_warnings");
                            }
                            else
                            {
                                timings.RecordReason("snapshot_outcome", "pkg_not_clean");
                            }
                            failedSnapshotPkgs.insert(depId);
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
                            timings.RecordReason("snapshot_outcome", "pkg_deps_unpub");
                            failedSnapshotPkgs.insert(depId);
                            continue;
                        }
                        fallbackTimer.Finish();
                        const auto k_SerializeStart = std::chrono::steady_clock::now();
                        std::string serFailReason;
                        auto bytes =
                            SerializePackageSnapshot(sec, k_BaseCtxDigest, depId, depCanonRoot, k_Surf, *k_Deps,
                                                     depProgram, k_RepBit, &m_PkgRoots, &serFailReason);
                        timings.m_Snapshots.m_SerializeMs += std::chrono::duration<double, std::milli>(
                                                                 std::chrono::steady_clock::now() - k_SerializeStart)
                                                                 .count();
                        if (bytes)
                        {
                            timings.Measure("pkg_snapshot_write",
                                            [&]
                                            {
                                                return WritePackageSnapshot(k_PkgCacheDir, k_SlotFilename, *bytes);
                                            });
                            const auto k_ReparseStart = std::chrono::steady_clock::now();
                            auto parsed = ParsePackageSnapshot(sec, depId, k_BaseCtxDigest, std::move(*bytes));
                            timings.m_Snapshots.m_ReparseMs += std::chrono::duration<double, std::milli>(
                                                                   std::chrono::steady_clock::now() - k_ReparseStart)
                                                                   .count();
                            if (parsed)
                            {
                                m_PkgUpstreamStates[depId] = {k_Surf, k_RepBit};
                                auto [it, _] = m_LoadedPkgSnapshots.insert_or_assign(depId, std::move(*parsed));
                                m_ActivePkgSnapshots[depId] = &it->second;
                                ++timings.m_Snapshots.m_PublishedPkg;
                                timings.RecordReason("snapshot_outcome", "pkg_published");
                            }
                            else
                            {
                                timings.RecordReason("snapshot_outcome", "pkg_reparse_failed");
                                failedSnapshotPkgs.insert(depId);
                            }
                        }
                        else
                        {
                            if (serFailReason.starts_with("inner:unit_blob_write_failed"))
                            {
                                timings.RecordReason("snapshot_outcome", "pkg_serialize_unit_blob");
                            }
                            else if (serFailReason == "inner:unit_not_clean_or_embeds")
                            {
                                timings.RecordReason("snapshot_outcome", "pkg_serialize_unclean");
                            }
                            else if (serFailReason == "inner:dropped_async_ops")
                            {
                                timings.RecordReason("snapshot_outcome", "pkg_serialize_async");
                            }
                            else if (serFailReason == "inner:lazy_or_skipped_fn" || serFailReason == "inner:lazy_synth")
                            {
                                timings.RecordReason("snapshot_outcome", "pkg_serialize_lazy");
                            }
                            else
                            {
                                timings.RecordReason("snapshot_outcome", "pkg_serialize_failed");
                            }
                            failedSnapshotPkgs.insert(depId);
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
