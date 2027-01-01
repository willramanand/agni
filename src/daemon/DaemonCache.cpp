#include "daemon/DaemonCache.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <vector>

#include "base/Digest.hpp"
#include "base/FileMetadata.hpp"
#include "base/Hash.hpp"
#include "cache/Files.hpp"
#include "cache/snapshot/PackageStore.hpp"
#include "cache/snapshot/SnapshotStore.hpp"
#include "cache/snapshot/SyntaxCodec.hpp"
#include "cache/StatIndex.hpp"
#include "cache/SurfaceDependencies.hpp"
#include "Daemon.hpp"
#include "daemon/DaemonBudget.hpp"
#include "daemon/FileClock.hpp"
#include "daemon/Lru.hpp"
#include "daemon/MetadataCache.hpp"
#include "daemon/ModuleCache.hpp"
#include "daemon/SnapshotCache.hpp"
#include "daemon/WarmProgram.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "model/BodyEffects.hpp"
#include "model/BodySummaries.hpp"
#include "model/BodySummary.hpp"
#include "model/Function.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/SurfaceHash.hpp"
#include "model/Unit.hpp"
#include "partition/Reachability.hpp"
#include "platform/Environment.hpp"
#include "platform/FileStat.hpp"
#include "platform/Files.hpp"
#include "source/ExportRoute.hpp"
#include "source/InputProbe.hpp"
#include "source/ModuleLookup.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"

namespace Agni
{

namespace Fs = std::filesystem;

using DaemonInternal::StatOutsideRacyWindow;
using DaemonInternal::WallNowNs;
namespace
{

void AppendDigest(std::string& key, const Digest& digest)
{
    for (const auto k_Byte : digest)
    {
        key.push_back(static_cast<char>(k_Byte));
    }
}

auto CacheKeyWithSecret(const Fs::path& file, const Digest& secret) -> std::string
{
    std::string key = file.generic_string();
    key.push_back('\0');
    AppendDigest(key, secret);
    return key;
}

auto EstimateStatIndexBytes(const std::unordered_map<std::string, StatIndexEntry>& entries) -> size_t
{
    size_t total = 64;
    for (const auto& [k_K, k_V] : entries)
    {
        total += k_K.size() + k_V.m_Path.size() + sizeof(StatIndexEntry) + 64;
    }
    return total;
}

auto StringHeapBytes(const std::string& s) noexcept -> size_t
{
    static const size_t k_InlineCap = std::string{}.capacity();
    const size_t k_Cap = s.capacity();
    return k_Cap > k_InlineCap ? (k_Cap + 1) : 0;
}

auto StringVecBytes(const std::vector<std::string>& vec) noexcept -> size_t
{
    size_t total = vec.capacity() * sizeof(std::string);
    for (const auto& s : vec)
    {
        total += StringHeapBytes(s);
    }
    return total;
}

auto BitVectorBytes(const std::vector<bool>& vec) noexcept -> size_t
{
    return ((vec.capacity() + 63U) / 64U) * 8U;
}

auto EstimateRecordedEffectBytes(const RecordedEffect& fx) noexcept -> size_t
{
    return StringHeapBytes(fx.m_Primary) + StringHeapBytes(fx.m_Member) + StringVecBytes(fx.m_Args);
}

auto EstimateReceiverViewBytes(const SummaryReceiverView& rv) noexcept -> size_t
{
    size_t total = StringHeapBytes(rv.m_LinkName) + rv.m_View.m_Entries.capacity() * sizeof(ReceiverViewEntry);
    for (const auto& entry : rv.m_View.m_Entries)
    {
        total += StringVecBytes(entry.m_FieldNames) + entry.m_FieldIndices.capacity() * sizeof(size_t);
    }
    return total;
}

auto EstimateSummaryBytes(const SummaryFile& file) -> size_t
{
    size_t total = sizeof(SummaryFile) + file.m_Units.capacity() * sizeof(UnitSummary);
    for (const auto& u : file.m_Units)
    {
        total += u.m_Deps.capacity() * sizeof(Digest);
        total += u.m_Functions.capacity() * sizeof(SummaryFunction);
        for (const auto& f : u.m_Functions)
        {
            total += StringHeapBytes(f.m_Name) + BitVectorBytes(f.m_Replaces);
        }
        total += u.m_Effects.capacity() * sizeof(RecordedEffect);
        for (const auto& fx : u.m_Effects)
        {
            total += EstimateRecordedEffectBytes(fx);
        }
        total += u.m_SurfaceDeps.capacity() * sizeof(SurfaceDependency);
        total += u.m_InferredViews.capacity() * sizeof(SummaryReceiverView);
        for (const auto& rv : u.m_InferredViews)
        {
            total += EstimateReceiverViewBytes(rv);
        }
    }
    return total;
}

auto EstimateReachBytes(const SummaryReachMap& map) -> size_t
{
    constexpr size_t k_OuterNodeOverhead =
        sizeof(void*) * 2 + sizeof(std::string) + sizeof(std::unordered_map<std::string, SummaryFunctionReach>);
    constexpr size_t k_InnerNodeOverhead = sizeof(void*) * 2 + sizeof(std::string) + sizeof(SummaryFunctionReach);
    size_t total = sizeof(SummaryReachMap) + map.m_Units.bucket_count() * sizeof(void*);
    for (const auto& unitEntry : map.m_Units)
    {
        total += k_OuterNodeOverhead + StringHeapBytes(unitEntry.first);
        total += unitEntry.second.bucket_count() * sizeof(void*);
        for (const auto& fnEntry : unitEntry.second)
        {
            total += k_InnerNodeOverhead + StringHeapBytes(fnEntry.first) + StringHeapBytes(fnEntry.second.m_LinkName);
            total += StringVecBytes(fnEntry.second.m_Callees);
            total += StringVecBytes(fnEntry.second.m_NominalTypes);
        }
    }
    return total;
}

auto EstimateDiagnosticBytes(const Diagnostic& diag) noexcept -> size_t
{
    size_t total = StringHeapBytes(diag.m_Code) + StringHeapBytes(diag.m_Message);
    total += diag.m_Related.capacity() * sizeof(std::pair<Location, std::string>);
    for (const auto& rel : diag.m_Related)
    {
        total += StringHeapBytes(rel.second);
    }
    if (diag.m_Fix.has_value())
    {
        total += StringHeapBytes(*diag.m_Fix);
    }
    if (diag.m_Facts.has_value())
    {
        total += StringHeapBytes(diag.m_Facts->m_Kind) + StringHeapBytes(diag.m_Facts->m_Rule) +
                 StringHeapBytes(diag.m_Facts->m_Operation) + StringHeapBytes(diag.m_Facts->m_Place) +
                 diag.m_Facts->m_Origin.capacity() * sizeof(DiagnosticOrigin) + StringVecBytes(diag.m_Facts->m_Notes) +
                 diag.m_Facts->m_Reviews.capacity() * sizeof(ReviewedFix);
        for (const auto& origin : diag.m_Facts->m_Origin)
        {
            total += StringHeapBytes(origin.m_Role) + StringHeapBytes(origin.m_Message);
        }
        for (const auto& review : diag.m_Facts->m_Reviews)
        {
            total += StringHeapBytes(review.m_Title) + StringHeapBytes(review.m_File) +
                     StringHeapBytes(review.m_OriginalSha256) +
                     review.m_Edits.capacity() * sizeof(std::pair<Span, std::string>);
            for (const auto& edit : review.m_Edits)
            {
                total += StringHeapBytes(edit.second);
            }
        }
    }
    total += diag.m_MachineEdits.capacity() * sizeof(MachineFixEdit);
    for (const auto& edit : diag.m_MachineEdits)
    {
        total +=
            StringHeapBytes(edit.m_File) + StringHeapBytes(edit.m_Replacement) + StringHeapBytes(edit.m_Applicability);
    }
    return total;
}

auto EstimateBodySummariesBytes(const BodySummaries& bs) -> size_t
{
    constexpr size_t k_PtrMapNodeOverhead = sizeof(void*) * 2 + sizeof(std::string) + sizeof(const UnitSummary*);
    size_t total = sizeof(BodySummaries) + StringHeapBytes(bs.m_Context) + StringHeapBytes(bs.m_StdContext);
    total += EstimateSummaryBytes(bs.m_Loaded) + EstimateSummaryBytes(bs.m_StdLoaded);
    for (const auto* map : {&bs.m_ByPredict, &bs.m_BySource, &bs.m_StdByPredict, &bs.m_StdBySource})
    {
        total += map->bucket_count() * sizeof(void*);
        for (const auto& entry : *map)
        {
            total += k_PtrMapNodeOverhead + StringHeapBytes(entry.first);
        }
    }
    total += bs.m_Observations.capacity() * sizeof(SummaryObservation);
    for (const auto& obs : bs.m_Observations)
    {
        total += StringHeapBytes(obs.m_FirstFunction);
        total += obs.m_Excluded.size() * (sizeof(void*) * 4 + sizeof(std::string_view) + sizeof(uint64_t));
        total += obs.m_Functions.bucket_count() * sizeof(void*);
        for (const auto& fnEntry : obs.m_Functions)
        {
            total += (sizeof(void*) * 2 + sizeof(std::string) + sizeof(BodyEffects)) + StringHeapBytes(fnEntry.first);
        }
        total += obs.m_BorrowReports.capacity() * sizeof(const Function*);
    }
    return total;
}

auto EstimateWarmProgramBytes(const WarmProgramEntry& entry) -> size_t
{
    size_t total = sizeof(WarmProgramEntry) + 4096;
    if (entry.m_RootSource)
    {
        total += entry.m_RootSource->m_Path.size() + entry.m_RootSource->m_Text.size() + 64;
    }
    if (entry.m_Program)
    {
        for (const auto& u : entry.m_Program->m_Units)
        {
            // Heuristic: checked AST + tables are roughly ~12x source size.
            total += u->m_Source ? (u->m_Source->m_Text.size() * 12 + 4096) : 4096;
            total += u->m_Embedded.capacity() * sizeof(Unit::EmbeddedFile);
            for (const auto& emb : u->m_Embedded)
            {
                total += StringHeapBytes(emb.m_Path) + StringHeapBytes(emb.m_Bytes);
            }
        }
    }
    total += entry.m_NonRootStamps.capacity() * sizeof(WarmUnitStamp);
    for (const auto& stamp : entry.m_NonRootStamps)
    {
        total += StringHeapBytes(stamp.m_CanonicalPath) +
                 stamp.m_EmbeddedStats.capacity() * sizeof(std::tuple<std::string, FileStatMeta, Digest>);
        for (const auto& embStat : stamp.m_EmbeddedStats)
        {
            total += StringHeapBytes(std::get<0>(embStat));
        }
    }
    total += entry.m_UniqueProbes.capacity() * sizeof(InputProbe);
    for (const auto& probe : entry.m_UniqueProbes)
    {
        total += StringHeapBytes(probe.m_Path) + StringHeapBytes(probe.m_Other) + StringHeapBytes(probe.m_Result);
    }
    total += entry.m_UnitHadSkippedBodies.capacity() * sizeof(uint8_t);
    total += StringVecBytes(entry.m_UnitInputs);
    total += StringVecBytes(entry.m_SourceFingerprints);
    total += entry.m_InterfaceFingerprints.capacity() * sizeof(std::pair<std::string, size_t>);
    for (const auto& fp : entry.m_InterfaceFingerprints)
    {
        total += StringHeapBytes(fp.first);
    }
    total += entry.m_SourceDigests.capacity() * sizeof(Digest);
    total += StringVecBytes(entry.m_InterfaceSurfaceHashes);
    total += entry.m_UnitsByModule.bucket_count() * sizeof(void*);
    for (const auto& modEntry : entry.m_UnitsByModule)
    {
        total += (sizeof(void*) * 2 + sizeof(std::string) + sizeof(std::vector<size_t>)) +
                 StringHeapBytes(modEntry.first) + modEntry.second.capacity() * sizeof(size_t);
    }
    if (entry.m_CachedSummaryReach)
    {
        total += EstimateReachBytes(*entry.m_CachedSummaryReach);
    }
    if (entry.m_CachedBodySummaries)
    {
        total += EstimateBodySummariesBytes(*entry.m_CachedBodySummaries);
    }
    total += entry.m_UnitWarnings.capacity() * sizeof(std::vector<Diagnostic>);
    for (const auto& list : entry.m_UnitWarnings)
    {
        total += list.capacity() * sizeof(Diagnostic);
        for (const auto& diag : list)
        {
            total += EstimateDiagnosticBytes(diag);
        }
    }
    total += entry.m_ExtraNonRootWarnings.capacity() * sizeof(Diagnostic);
    for (const auto& diag : entry.m_ExtraNonRootWarnings)
    {
        total += EstimateDiagnosticBytes(diag);
    }
    return total;
}

struct CachedModuleSource
{
    FileStatMeta m_Stat{};
    int64_t m_StoredAtNs = 0;
    std::string m_SourceText;
    std::vector<uint32_t> m_LineStarts;
    std::vector<Span> m_SkipSpans;
    std::shared_ptr<const std::string> m_EncodedAst;
};

// NOLINTNEXTLINE(bugprone-exception-escape): std::unordered_map move allocates
// on MSVC
struct CachedStatIndex
{
    FileStatMeta m_Stat{};
    int64_t m_StoredAtNs = 0;
    std::unordered_map<std::string, StatIndexEntry> m_Entries;
};

struct CachedSummaryFile
{
    FileStatMeta m_Stat{};
    int64_t m_StoredAtNs = 0;
    SummaryFile m_Summary;
};

// NOLINTNEXTLINE(bugprone-exception-escape): SummaryReachMap move allocates on
// MSVC
struct CachedSummaryReach
{
    FileStatMeta m_Stat{};
    int64_t m_StoredAtNs = 0;
    SummaryReachMap m_Reach;
};

struct CachedStdSnapshot
{
    std::shared_ptr<const StdSnapshot> m_Snapshot;
};

struct CachedPackageSnapshot
{
    FileStatMeta m_Stat{};
    int64_t m_StoredAtNs = 0;
    Digest m_ContentDigest{};
    std::shared_ptr<const PackageSnapshot> m_Snapshot;
};

auto EstimateStdSnapshotBytes(const StdSnapshot& snap) -> size_t
{
    size_t total = sizeof(StdSnapshot) + snap.RawView().size() + 256;
    for (const auto& u : snap.m_Units)
    {
        total += sizeof(StdSnapshotUnitIndex) + u.m_ModuleName.size() + u.m_RelPath.size() + u.m_RuntimePath.size() +
                 u.m_DepModules.size() * 32 + 64;
    }
    for (const auto& r : snap.m_ExportRoutes)
    {
        total += sizeof(ModuleExportRoute) + r.m_FromModule.size() + r.m_SymbolName.size() + r.m_TargetModule.size() +
                 r.m_TargetSymbol.size() + r.m_Hops.size() * (sizeof(ModuleExportHop) + 48) + 64;
    }
    if (snap.m_DecodedProgTables)
    {
        total += snap.m_ProgSize * 2 + 1024;
    }
    return total;
}

auto EstimatePackageSnapshotBytes(const PackageSnapshot& snap) -> size_t
{
    size_t total = sizeof(PackageSnapshot) + snap.m_PackageId.size() +
                   snap.m_UpstreamDeps.size() * (sizeof(PackageSnapshotDep) + 32);
    for (const auto* inputs : {&snap.m_StdInputs, &snap.m_FacadeInputs})
    {
        for (const auto& input : *inputs)
        {
            total += sizeof(PackageSourceInput) + input.m_RelPath.size();
        }
    }
    for (const auto& [k_UpPkg, k_Input] : snap.m_UpstreamFacadeInputs)
    {
        total += sizeof(PackageSourceInput) + k_UpPkg.size() + k_Input.m_RelPath.size() + 32;
    }
    total += EstimateStdSnapshotBytes(snap.m_Bundle);
    return total;
}

auto StdSnapshotMemKey(const Digest& secret, const Digest& expectedContextDigest, const Digest& contentMac,
                       size_t byteSize) -> std::string
{
    std::string key;
    key.reserve(k_HashSize * 3 + sizeof(uint64_t));
    AppendDigest(key, secret);
    AppendDigest(key, expectedContextDigest);
    AppendDigest(key, contentMac);
    const auto k_Sz = static_cast<uint64_t>(byteSize);
    const auto k_Bytes = std::bit_cast<std::array<char, sizeof(k_Sz)>>(k_Sz);
    key.append(k_Bytes.data(), k_Bytes.size());
    return key;
}

auto PkgSnapshotMemKey(const Fs::path& canonicalPath, const Digest& secret, std::string_view expectedPackageId,
                       const Digest& expectedContextDigest) -> std::string
{
    const std::string k_PathStr = canonicalPath.generic_string();
    std::string key;
    key.reserve(k_PathStr.size() + 2 + k_HashSize * 2 + expectedPackageId.size());
    key.append(k_PathStr);
    key.push_back('\0');
    AppendDigest(key, secret);
    key.append(expectedPackageId.data(), expectedPackageId.size());
    key.push_back('\0');
    AppendDigest(key, expectedContextDigest);
    return key;
}

struct RegisteredStatsHook
{
    DaemonCacheOwner m_Owner = DaemonCacheOwner::Targets;
    DaemonExtraStatsHook m_Hook = nullptr;
};

constexpr size_t k_OwnerCount = static_cast<size_t>(DaemonCacheOwner::Count);
constexpr size_t k_MaxTrackedGenerations = 4096;

struct CacheState
{
    std::mutex m_SourcesMu;
    DaemonLru<std::string, CachedModuleSource> m_Sources{k_ModuleSourceCacheMaxEntries, k_ModuleSourceCacheMaxBytes};

    std::mutex m_StatMu;
    DaemonLru<std::string, CachedStatIndex> m_StatIndices{16, size_t{64} << 20U};

    std::mutex m_SummaryMu;
    DaemonLru<std::string, CachedSummaryFile> m_Summaries{32, size_t{64} << 20U};
    DaemonLru<std::string, CachedSummaryReach> m_Reaches{32, size_t{64} << 20U};

    std::mutex m_ProgramMu;
    // Keep up to 4 recent checked programs (e.g. O0 + O2, or two active
    // projects), capped at 384 MiB.
    DaemonLru<std::string, std::unique_ptr<WarmProgramEntry>> m_Programs{4, size_t{384} << 20U};
    std::unordered_map<std::string, uint64_t> m_ProgramGenerations;

    std::mutex m_SnapshotMu;
    // Bounded decoded snapshot caches for `std.agnimod` (16 entries / 64 MiB) and
    // `.agnipkgmod` (48 entries / 64 MiB) so warm daemon requests reuse decoded
    // tables without disk re-parse.
    DaemonLru<std::string, CachedStdSnapshot> m_StdSnapshots{16, size_t{64} << 20U};
    DaemonLru<std::string, CachedPackageSnapshot> m_PkgSnapshots{48, size_t{64} << 20U};

    std::mutex m_HooksMu;
    std::vector<DaemonExtraEvictHook> m_ExtraEvictHooks;
    std::vector<RegisteredStatsHook> m_ExtraStatsHooks;

    std::mutex m_BudgetMu;
    bool m_BudgetInitialized = false;
    DaemonBudgetConfig m_BudgetConfig;
};

struct OwnerCounters
{
    std::atomic<uint64_t> m_Admissions{0};
    std::atomic<uint64_t> m_Promotions{0};
    std::atomic<uint64_t> m_Reuses{0};
    std::atomic<uint64_t> m_Evictions{0};
    std::atomic<uint64_t> m_AdmitBlocked{0};
    std::atomic<uint64_t> m_BytesEvicted{0};
    std::atomic<uint64_t> m_BytesSaved{0};
};

struct CacheCounters
{
    std::atomic<bool> m_RequestHit{false};
    std::atomic<uint64_t> m_AstReuseCount{0};
    std::atomic<uint64_t> m_AstMissCount{0};
    std::atomic<uint64_t> m_AstCorruptFallbackCount{0};
    std::atomic<uint64_t> m_SnapshotMemHitCount{0};
    std::atomic<uint64_t> m_SnapshotMemMissCount{0};
    std::array<OwnerCounters, k_OwnerCount> m_Owners{};
    std::atomic<uint64_t> m_PinnedBytes{0};
    std::atomic<uint64_t> m_PinnedCount{0};
    std::atomic<uint64_t> m_TransientBytes{0};
    std::atomic<uint64_t> m_PeakTransientBytes{0};
    std::atomic<uint64_t> m_Trims{0};
    std::atomic<uint64_t> m_StalePublishSuppressed{0};
    std::atomic<uint64_t> m_Cancellations{0};
    std::atomic<bool> m_RequestCancelled{false};
    std::mutex m_AstTraceMu;
};

auto Counters() noexcept -> CacheCounters&
{
    static CacheCounters instance;
    return instance;
}

auto AstTraceEnabled() -> bool
{
    if (!DaemonIsServerProcess())
    {
        return false;
    }
    const auto k_V = TryAgniEnv("DAEMON_AST_TRACE");
    return k_V && *k_V == "1";
}

auto SnapshotTraceEnabled() -> bool
{
    if (!DaemonIsServerProcess())
    {
        return false;
    }
    const auto k_V = TryAgniEnv("DAEMON_SNAPSHOT_TRACE");
    if (k_V && *k_V == "1")
    {
        return true;
    }
    return AstTraceEnabled();
}

void TraceSnapshotLine(std::string_view line)
{
    if (!SnapshotTraceEnabled())
    {
        return;
    }
    const std::lock_guard<std::mutex> k_Lock(Counters().m_AstTraceMu);
    std::cerr << line << '\n';
}

auto AstFaultMode() -> std::string
{
    if (!DaemonIsServerProcess())
    {
        return {};
    }
    const auto k_Fault = TryAgniEnv("DAEMON_AST_FAULT");
    return (k_Fault && *k_Fault) ? **k_Fault : std::string{};
}

void TraceAstLine(std::string_view line)
{
    if (!AstTraceEnabled())
    {
        return;
    }
    const std::lock_guard<std::mutex> k_Lock(Counters().m_AstTraceMu);
    std::cerr << line << '\n';
}

auto State() -> CacheState&
{
    static CacheState instance;
    return instance;
}

constexpr auto OwnerIdx(DaemonCacheOwner owner) noexcept -> size_t
{
    return static_cast<size_t>(owner);
}

auto CurrentBudgetConfig() -> DaemonBudgetConfig
{
    auto& st = State();
    const std::lock_guard<std::mutex> k_Lock(st.m_BudgetMu);
    if (!st.m_BudgetInitialized)
    {
        st.m_BudgetConfig = ResolveDaemonBudgetConfig();
        st.m_BudgetInitialized = true;
    }
    return st.m_BudgetConfig;
}

template <typename PutRes>
void RecordPutResult(DaemonCacheOwner owner, const PutRes& res) noexcept
{
    auto& c = Counters().m_Owners[OwnerIdx(owner)];
    if (res.m_Admitted)
    {
        c.m_Admissions.fetch_add(1, std::memory_order_relaxed);
    }
    else
    {
        c.m_AdmitBlocked.fetch_add(1, std::memory_order_relaxed);
    }
    if (res.m_EvictedCount > 0)
    {
        c.m_Evictions.fetch_add(res.m_EvictedCount, std::memory_order_relaxed);
        c.m_BytesEvicted.fetch_add(res.m_EvictedBytes, std::memory_order_relaxed);
    }
}

void RecordHit(DaemonCacheOwner owner, size_t entryBytes, bool promoted) noexcept
{
    auto& c = Counters().m_Owners[OwnerIdx(owner)];
    c.m_Reuses.fetch_add(1, std::memory_order_relaxed);
    c.m_BytesSaved.fetch_add(static_cast<uint64_t>(entryBytes), std::memory_order_relaxed);
    if (promoted)
    {
        c.m_Promotions.fetch_add(1, std::memory_order_relaxed);
    }
}

void RecordEviction(DaemonCacheOwner owner, uint64_t count, uint64_t bytes) noexcept
{
    if (count == 0 && bytes == 0)
    {
        return;
    }
    auto& c = Counters().m_Owners[OwnerIdx(owner)];
    if (count > 0)
    {
        c.m_Evictions.fetch_add(count, std::memory_order_relaxed);
    }
    if (bytes > 0)
    {
        c.m_BytesEvicted.fetch_add(bytes, std::memory_order_relaxed);
    }
}

auto CollectExtraStats(std::array<std::pair<uint64_t, uint64_t>, k_OwnerCount>& out) -> uint64_t
{
    out.fill({0, 0});
    std::vector<RegisteredStatsHook> hooks;
    {
        const std::lock_guard<std::mutex> k_Lock(State().m_HooksMu);
        hooks = State().m_ExtraStatsHooks;
    }
    uint64_t totalBytes = 0;
    for (const auto& reg : hooks)
    {
        if (!reg.m_Hook || OwnerIdx(reg.m_Owner) >= k_OwnerCount)
        {
            continue;
        }
        const auto [k_Entries, k_Bytes] = reg.m_Hook();
        auto& slot = out[OwnerIdx(reg.m_Owner)];
        slot.first += k_Entries;
        slot.second += k_Bytes;
        totalBytes += k_Bytes;
    }
    return totalBytes;
}

auto ExtraStatsBytes() -> uint64_t
{
    std::array<std::pair<uint64_t, uint64_t>, k_OwnerCount> extra{};
    return CollectExtraStats(extra);
}

auto TotalLruBytes() -> uint64_t
{
    uint64_t total = 0;
    {
        const std::lock_guard<std::mutex> k_Lock(State().m_SourcesMu);
        total += static_cast<uint64_t>(State().m_Sources.TotalBytes());
    }
    {
        const std::lock_guard<std::mutex> k_Lock(State().m_StatMu);
        total += static_cast<uint64_t>(State().m_StatIndices.TotalBytes());
    }
    {
        const std::lock_guard<std::mutex> k_Lock(State().m_SummaryMu);
        total += static_cast<uint64_t>(State().m_Summaries.TotalBytes() + State().m_Reaches.TotalBytes());
    }
    {
        const std::lock_guard<std::mutex> k_Lock(State().m_ProgramMu);
        total += static_cast<uint64_t>(State().m_Programs.TotalBytes());
    }
    {
        const std::lock_guard<std::mutex> k_Lock(State().m_SnapshotMu);
        total += static_cast<uint64_t>(State().m_StdSnapshots.TotalBytes() + State().m_PkgSnapshots.TotalBytes());
    }
    return total;
}

auto CurrentRetainedBytes() -> uint64_t
{
    return TotalLruBytes() + ExtraStatsBytes();
}

auto TryEvictOneFromSlot(size_t slot, uint64_t& evictedBytesOut) -> bool
{
    size_t evictedBytes = 0;
    bool evicted = false;
    DaemonCacheOwner owner = DaemonCacheOwner::Sources;
    switch (slot)
    {
    case 0:
        owner = DaemonCacheOwner::Sources;
        {
            const std::lock_guard<std::mutex> k_Lock(State().m_SourcesMu);
            evicted = State().m_Sources.EvictOldest(&evictedBytes);
        }
        break;
    case 1:
        owner = DaemonCacheOwner::StatIndex;
        {
            const std::lock_guard<std::mutex> k_Lock(State().m_StatMu);
            evicted = State().m_StatIndices.EvictOldest(&evictedBytes);
        }
        break;
    case 2:
        owner = DaemonCacheOwner::Summaries;
        {
            const std::lock_guard<std::mutex> k_Lock(State().m_SummaryMu);
            evicted = State().m_Summaries.EvictOldest(&evictedBytes);
        }
        break;
    case 3:
        owner = DaemonCacheOwner::Summaries;
        {
            const std::lock_guard<std::mutex> k_Lock(State().m_SummaryMu);
            evicted = State().m_Reaches.EvictOldest(&evictedBytes);
        }
        break;
    case 4:
        owner = DaemonCacheOwner::Snapshots;
        {
            const std::lock_guard<std::mutex> k_Lock(State().m_SnapshotMu);
            evicted = State().m_PkgSnapshots.EvictOldest(&evictedBytes);
        }
        break;
    case 5:
        owner = DaemonCacheOwner::Snapshots;
        {
            const std::lock_guard<std::mutex> k_Lock(State().m_SnapshotMu);
            evicted = State().m_StdSnapshots.EvictOldest(&evictedBytes);
        }
        break;
    case 6:
        owner = DaemonCacheOwner::Programs;
        {
            const std::lock_guard<std::mutex> k_Lock(State().m_ProgramMu);
            evicted = State().m_Programs.EvictOldest(&evictedBytes);
        }
        break;
    default:
        return false;
    }
    if (evicted)
    {
        evictedBytesOut = static_cast<uint64_t>(evictedBytes);
        RecordEviction(owner, 1, evictedBytesOut);
    }
    return evicted;
}

void InvokeExtraEvictHooks(const std::array<std::pair<uint64_t, uint64_t>, k_OwnerCount>& beforeStats)
{
    std::vector<DaemonExtraEvictHook> hooks;
    {
        const std::lock_guard<std::mutex> k_Lock(State().m_HooksMu);
        hooks = State().m_ExtraEvictHooks;
    }
    for (const auto k_Hook : hooks)
    {
        k_Hook();
    }
    std::array<std::pair<uint64_t, uint64_t>, k_OwnerCount> afterStats{};
    (void)CollectExtraStats(afterStats);
    for (size_t i = 0; i < k_OwnerCount; ++i)
    {
        const uint64_t k_EvictedEntries =
            beforeStats[i].first > afterStats[i].first ? beforeStats[i].first - afterStats[i].first : 0;
        const uint64_t k_EvictedBytes =
            beforeStats[i].second > afterStats[i].second ? beforeStats[i].second - afterStats[i].second : 0;
        if (k_EvictedEntries > 0 || k_EvictedBytes > 0)
        {
            RecordEviction(static_cast<DaemonCacheOwner>(i), k_EvictedEntries, k_EvictedBytes);
        }
    }
}

void TrimToTargetBytes(const DaemonBudgetConfig& cfg, uint64_t targetBytes)
{
    std::array<std::pair<uint64_t, uint64_t>, k_OwnerCount> extraBefore{};
    const uint64_t k_ExtraBytes = CollectExtraStats(extraBefore);
    uint64_t retained = TotalLruBytes() + k_ExtraBytes;
    const uint64_t k_PinnedInitial = Counters().m_PinnedBytes.load(std::memory_order_relaxed);
    if (retained + k_PinnedInitial <= targetBytes)
    {
        return;
    }
    Counters().m_Trims.fetch_add(1, std::memory_order_relaxed);
    constexpr size_t k_SlotCount = 7;
    while (true)
    {
        const uint64_t k_Pinned = Counters().m_PinnedBytes.load(std::memory_order_relaxed);
        const uint64_t k_Used = retained > std::numeric_limits<uint64_t>::max() - k_Pinned
                                    ? std::numeric_limits<uint64_t>::max()
                                    : retained + k_Pinned;
        if (k_Used <= targetBytes)
        {
            return;
        }
        bool anyEvicted = false;
        for (size_t slot = 0; slot < k_SlotCount; ++slot)
        {
            uint64_t evictedBytes = 0;
            if (TryEvictOneFromSlot(slot, evictedBytes))
            {
                anyEvicted = true;
                retained = retained > evictedBytes ? retained - evictedBytes : 0;
                const uint64_t k_CurPinned = Counters().m_PinnedBytes.load(std::memory_order_relaxed);
                const uint64_t k_CurUsed = retained > std::numeric_limits<uint64_t>::max() - k_CurPinned
                                               ? std::numeric_limits<uint64_t>::max()
                                               : retained + k_CurPinned;
                if (k_CurUsed <= targetBytes)
                {
                    return;
                }
            }
        }
        if (!anyEvicted)
        {
            break;
        }
    }
    const uint64_t k_PinnedAfter = Counters().m_PinnedBytes.load(std::memory_order_relaxed);
    const uint64_t k_UsedAfter = retained > std::numeric_limits<uint64_t>::max() - k_PinnedAfter
                                     ? std::numeric_limits<uint64_t>::max()
                                     : retained + k_PinnedAfter;
    if (cfg.m_Mode == DaemonBudgetMode::Enforce && k_UsedAfter > targetBytes && k_ExtraBytes > 0)
    {
        InvokeExtraEvictHooks(extraBefore);
    }
}

auto ShouldAdmit(DaemonCacheOwner owner, size_t entryBytes) -> bool
{
    const DaemonBudgetConfig k_Cfg = CurrentBudgetConfig();
    if (k_Cfg.m_Mode == DaemonBudgetMode::Off || k_Cfg.IsOwnerDisabled(owner))
    {
        Counters().m_Owners[OwnerIdx(owner)].m_AdmitBlocked.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    if (k_Cfg.m_Mode == DaemonBudgetMode::Accounting)
    {
        return true;
    }
    const uint64_t k_AdmitLimit =
        k_Cfg.m_HighWatermarkBytes > 0 ? k_Cfg.m_HighWatermarkBytes : k_Cfg.m_WorkerTargetBytes;
    const auto k_Bytes = static_cast<uint64_t>(entryBytes);
    if (k_Bytes > k_AdmitLimit)
    {
        Counters().m_Owners[OwnerIdx(owner)].m_AdmitBlocked.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    const auto k_Fits = [&]() -> bool
    {
        const uint64_t k_Retained = CurrentRetainedBytes();
        const uint64_t k_Pinned = Counters().m_PinnedBytes.load(std::memory_order_relaxed);
        const uint64_t k_Used = k_Retained > std::numeric_limits<uint64_t>::max() - k_Pinned
                                    ? std::numeric_limits<uint64_t>::max()
                                    : k_Retained + k_Pinned;
        return k_Used <= k_AdmitLimit && k_Bytes <= (k_AdmitLimit - k_Used);
    };
    if (!k_Fits())
    {
        const uint64_t k_Headroom = k_AdmitLimit > k_Bytes ? k_AdmitLimit - k_Bytes : uint64_t{0};
        const uint64_t k_TrimTarget = std::min(k_Cfg.m_LowWatermarkBytes, k_Headroom);
        TrimToTargetBytes(k_Cfg, k_TrimTarget);
        if (!k_Fits())
        {
            Counters().m_Owners[OwnerIdx(owner)].m_AdmitBlocked.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
    }
    return true;
}

void PruneGenerationsLocked(const std::string& keepKey)
{
    auto& gens = State().m_ProgramGenerations;
    if (gens.size() <= k_MaxTrackedGenerations)
    {
        return;
    }
    for (auto it = gens.begin(); it != gens.end() && gens.size() > k_MaxTrackedGenerations;)
    {
        if (it->first != keepKey && State().m_Programs.EntryBytes(it->first) == 0)
        {
            it = gens.erase(it);
        }
        else
        {
            ++it;
        }
    }
}

} // namespace

// --- 1. Module Source & Parsed-AST Cache ---

namespace
{
auto StatCacheTrustworthy(const FileStatMeta& st, int64_t nowNs) -> bool
{
    return (st.m_FileIdLo != 0 || st.m_FileIdHi != 0) && StatOutsideRacyWindow(st, nowNs);
}

void StoreModuleSourceImpl(const Fs::path& canonicalPath, const FileStatMeta& stat, const Source& source,
                           std::vector<Span> skipSpans, std::shared_ptr<const std::string> encodedAst,
                           uint64_t nodeCount)
{
    if (!DaemonIsServerProcess() || !source.m_Diagnostics.empty() || !source.m_Warnings.empty())
    {
        return;
    }
    // Verify the file was not modified concurrently between pre-read stat and
    // store.
    const auto k_StAfter = QueryFileStat(canonicalPath);
    if (!k_StAfter || *k_StAfter != stat || stat.m_Size != source.m_Text.size())
    {
        return;
    }
    const int64_t k_StoredNs = WallNowNs();
    const size_t k_AstBytes = encodedAst ? encodedAst->size() : 0;
    const size_t k_SkipBytes = skipSpans.size() * sizeof(Span);
    CachedModuleSource entry;
    entry.m_Stat = stat;
    entry.m_StoredAtNs = k_StoredNs;
    entry.m_SourceText = source.m_Text;
    entry.m_LineStarts = source.m_LineStarts;
    entry.m_SkipSpans = std::move(skipSpans);
    entry.m_EncodedAst = std::move(encodedAst);
    const size_t k_Bytes =
        entry.m_SourceText.size() + entry.m_LineStarts.size() * sizeof(uint32_t) + k_SkipBytes + k_AstBytes + 128;
    const bool k_HasAst = (k_AstBytes > 0);
    if (!ShouldAdmit(DaemonCacheOwner::Sources, k_Bytes))
    {
        return;
    }
    bool admitted = false;
    {
        const std::lock_guard<std::mutex> k_Lock(State().m_SourcesMu);
        const auto k_Res = State().m_Sources.PutTracked(canonicalPath.generic_string(), std::move(entry), k_Bytes);
        RecordPutResult(DaemonCacheOwner::Sources, k_Res);
        admitted = k_Res.m_Admitted;
    }
    DaemonTrimCachesIfNeeded(false);
    if (admitted && k_HasAst)
    {
        TraceAstLine("daemon-ast store path=" + canonicalPath.generic_string() +
                     " bytes=" + std::to_string(k_AstBytes) + " nodes=" + std::to_string(nodeCount));
    }
}
} // namespace

auto DaemonLookupModuleAst(const Fs::path& canonicalPath, size_t sourceLimit, ModuleAstLookup& out) -> bool
{
    out = ModuleAstLookup{};
    if (!DaemonIsServerProcess())
    {
        return false;
    }
    const auto k_CurStat = QueryFileStat(canonicalPath);
    if (!k_CurStat)
    {
        return false;
    }
    out.m_Stat = *k_CurStat;
    // Always enforce `source_limit` even on cache hit (a lowered limit must still
    // trigger TooLarge).
    if (k_CurStat->m_Size > sourceLimit)
    {
        return false;
    }
    const std::string k_Key = canonicalPath.generic_string();

    CachedModuleSource snapshot;
    bool found = false;
    bool statExact = false;
    bool promoted = false;
    size_t entryBytes = 0;
    std::string missReason = "not_cached";
    {
        const std::lock_guard<std::mutex> k_Lock(State().m_SourcesMu);
        if (const auto* entry = State().m_Sources.Get(k_Key, &promoted))
        {
            entryBytes = State().m_Sources.EntryBytes(k_Key);
            if (entry->m_Stat == *k_CurStat)
            {
                snapshot = *entry;
                found = true;
                statExact = true;
            }
            else if (entry->m_Stat.m_Size == k_CurStat->m_Size)
            {
                // Same size with updated mtime/ctime (e.g., rewritten identical file):
                // verify bytes once below so unchanged files still reuse the cached
                // line index and AST.
                snapshot = *entry;
                found = true;
                statExact = false;
            }
            else
            {
                // Size changed cleanly: evict stale entry so an old AST cannot linger.
                State().m_Sources.Erase(k_Key);
                missReason = "size_changed";
            }
        }
    }
    if (!found)
    {
        const uint64_t k_Misses = Counters().m_AstMissCount.fetch_add(1, std::memory_order_relaxed) + 1;
        TraceAstLine("daemon-ast miss path=" + k_Key + " reason=" + missReason + " misses=" + std::to_string(k_Misses));
        return false;
    }

    const int64_t k_NowNs = WallNowNs();
    if (statExact && StatOutsideRacyWindow(*k_CurStat, snapshot.m_StoredAtNs) &&
        StatOutsideRacyWindow(*k_CurStat, k_NowNs))
    {
        out.m_SourceHit = true;
        out.m_SourceText = std::move(snapshot.m_SourceText);
        out.m_LineStarts = std::move(snapshot.m_LineStarts);
        out.m_SkipSpans = std::move(snapshot.m_SkipSpans);
        out.m_AstBytes = std::move(snapshot.m_EncodedAst);
        out.m_AstHit = (out.m_AstBytes != nullptr);
        RecordHit(DaemonCacheOwner::Sources, entryBytes, promoted);
        DaemonNoteCacheHit();
        return true;
    }

    // Inside the 2-second racily-clean window (at store time or lookup time) or
    // mtime-touched with same size: read once from OS page cache and compare
    // bytes.
    auto read = ReadBounded(canonicalPath, sourceLimit);
    const auto k_StAfterRead = QueryFileStat(canonicalPath);
    if (read.m_Status != BoundedRead::Status::Ok)
    {
        return false;
    }
    if (read.m_Text == snapshot.m_SourceText)
    {
        if (k_StAfterRead && *k_StAfterRead == *k_CurStat)
        {
            const std::lock_guard<std::mutex> k_Lock(State().m_SourcesMu);
            if (auto* entry = State().m_Sources.Get(k_Key))
            {
                if (entry->m_SourceText == read.m_Text)
                {
                    entry->m_Stat = *k_CurStat;
                    entry->m_StoredAtNs = k_NowNs;
                }
            }
        }
        out.m_SourceHit = true;
        out.m_SourceText = std::move(read.m_Text);
        out.m_LineStarts = std::move(snapshot.m_LineStarts);
        out.m_SkipSpans = std::move(snapshot.m_SkipSpans);
        out.m_AstBytes = std::move(snapshot.m_EncodedAst);
        out.m_AstHit = (out.m_AstBytes != nullptr);
        RecordHit(DaemonCacheOwner::Sources, entryBytes, promoted);
        DaemonNoteCacheHit();
        return true;
    }
    // File changed within the same mtime/size tick: invalidate stale cache entry
    // and return fresh bytes so caller avoids re-reading disk.
    {
        const std::lock_guard<std::mutex> k_Lock(State().m_SourcesMu);
        if (const auto* entry = State().m_Sources.Get(k_Key))
        {
            if (entry->m_SourceText == snapshot.m_SourceText)
            {
                State().m_Sources.Erase(k_Key);
            }
        }
    }
    const uint64_t k_Misses = Counters().m_AstMissCount.fetch_add(1, std::memory_order_relaxed) + 1;
    TraceAstLine("daemon-ast miss path=" + k_Key + " reason=content_changed misses=" + std::to_string(k_Misses));
    out.m_SourceText = std::move(read.m_Text);
    return false;
}

auto DaemonLookupModuleSource(const Fs::path& canonicalPath, size_t sourceLimit, ModuleSourceLookup& out) -> bool
{
    out = ModuleSourceLookup{};
    ModuleAstLookup full;
    const bool k_Hit = DaemonLookupModuleAst(canonicalPath, sourceLimit, full);
    out.m_Stat = full.m_Stat;
    out.m_SourceText = std::move(full.m_SourceText);
    out.m_LineStarts = std::move(full.m_LineStarts);
    return k_Hit;
}

auto DaemonDecodeModuleAst(const Fs::path& canonicalPath, const std::string& bytes, size_t sourceSize, Module& out)
    -> bool
{
    const std::string k_Fault = AstFaultMode();
    bool decodedOk = false;
    if (k_Fault == "truncate")
    {
        const size_t k_Cut = bytes.size() / 2;
        decodedOk = DecodeModuleAst(std::string_view(bytes).substr(0, k_Cut), sourceSize, out);
    }
    else if (k_Fault == "corrupt")
    {
        std::string broken = bytes;
        if (broken.size() > k_AstCodecHeaderBytes)
        {
            const size_t k_Pos = k_AstCodecHeaderBytes + (broken.size() - k_AstCodecHeaderBytes) / 2;
            broken[k_Pos] = static_cast<char>(static_cast<unsigned char>(broken[k_Pos]) ^ 0x5AU);
        }
        else if (!broken.empty())
        {
            broken[0] = static_cast<char>(static_cast<unsigned char>(broken[0]) ^ 0x5AU);
        }
        decodedOk = DecodeModuleAst(broken, sourceSize, out);
    }
    else
    {
        decodedOk = DecodeModuleAst(bytes, sourceSize, out);
    }
    if (!decodedOk)
    {
        const uint64_t k_Fallbacks = Counters().m_AstCorruptFallbackCount.fetch_add(1, std::memory_order_relaxed) + 1;
        TraceAstLine("daemon-ast corrupt-fallback path=" + canonicalPath.generic_string() +
                     " fallbacks=" + std::to_string(k_Fallbacks));
        return false;
    }
    const uint64_t k_Reuses = Counters().m_AstReuseCount.fetch_add(1, std::memory_order_relaxed) + 1;
    DaemonNoteCacheHit();
    TraceAstLine("daemon-ast hit path=" + canonicalPath.generic_string() + " reuse_count=" + std::to_string(k_Reuses));
    return true;
}

void DaemonStoreModuleSource(const Fs::path& canonicalPath, const FileStatMeta& stat, const Source& source)
{
    StoreModuleSourceImpl(canonicalPath, stat, source, {}, nullptr, 0);
}

void DaemonStoreModuleAst(const Fs::path& canonicalPath, const FileStatMeta& stat, const Source& source,
                          const std::vector<Span>& skipSpans, const Module& module)
{
    if (!DaemonIsServerProcess() || !source.m_Diagnostics.empty() || !source.m_Warnings.empty())
    {
        return;
    }
    auto encoded = EncodeModuleAst(module);
    std::shared_ptr<const std::string> blob;
    uint64_t nodeCount = 0;
    if (encoded)
    {
        nodeCount = encoded->m_NodeCount;
        blob = std::make_shared<const std::string>(std::move(encoded->m_Bytes));
    }
    StoreModuleSourceImpl(canonicalPath, stat, source, skipSpans, std::move(blob), nodeCount);
}

auto DaemonAstReuseCount() noexcept -> uint64_t
{
    return Counters().m_AstReuseCount.load(std::memory_order_relaxed);
}

auto DaemonAstMissCount() noexcept -> uint64_t
{
    return Counters().m_AstMissCount.load(std::memory_order_relaxed);
}

auto DaemonAstCorruptFallbackCount() noexcept -> uint64_t
{
    return Counters().m_AstCorruptFallbackCount.load(std::memory_order_relaxed);
}

void DaemonResetAstReuseCount() noexcept
{
    Counters().m_AstReuseCount.store(0, std::memory_order_relaxed);
    Counters().m_AstMissCount.store(0, std::memory_order_relaxed);
    Counters().m_AstCorruptFallbackCount.store(0, std::memory_order_relaxed);
}

void DaemonNoteAstSkipMismatch(const std::filesystem::path& canonicalPath)
{
    const uint64_t k_Misses = Counters().m_AstMissCount.fetch_add(1, std::memory_order_relaxed) + 1;
    TraceAstLine("daemon-ast miss path=" + canonicalPath.generic_string() +
                 " reason=skip_mismatch misses=" + std::to_string(k_Misses));
}

auto DaemonAstFaultInjectionActive() noexcept -> bool
{
    return !AstFaultMode().empty();
}

// --- 2. Warm StatIndex Cache ---

auto DaemonLookupStatIndex(const Fs::path& file, const Digest& secret,
                           std::unordered_map<std::string, StatIndexEntry>& out) -> bool
{
    if (!DaemonIsServerProcess())
    {
        return false;
    }
    const int64_t k_NowNs = WallNowNs();
    const auto k_CurStat = QueryFileStat(file);
    if (!k_CurStat || !StatCacheTrustworthy(*k_CurStat, k_NowNs))
    {
        return false;
    }
    const std::string k_Key = CacheKeyWithSecret(file, secret);
    const std::lock_guard<std::mutex> k_Lock(State().m_StatMu);
    bool promoted = false;
    if (const auto* entry = State().m_StatIndices.Get(k_Key, &promoted))
    {
        if (entry->m_Stat == *k_CurStat && StatCacheTrustworthy(*k_CurStat, entry->m_StoredAtNs))
        {
            const size_t k_EntryBytes = State().m_StatIndices.EntryBytes(k_Key);
            out = entry->m_Entries;
            RecordHit(DaemonCacheOwner::StatIndex, k_EntryBytes, promoted);
            DaemonNoteCacheHit();
            return true;
        }
    }
    return false;
}

void DaemonStoreStatIndex(const Fs::path& file, const Digest& secret,
                          const std::unordered_map<std::string, StatIndexEntry>& entries)
{
    if (!DaemonIsServerProcess())
    {
        return;
    }
    const auto k_CurStat = QueryFileStat(file);
    if (!k_CurStat)
    {
        return;
    }
    CachedStatIndex item{*k_CurStat, WallNowNs(), entries};
    const size_t k_Bytes = EstimateStatIndexBytes(item.m_Entries);
    if (!ShouldAdmit(DaemonCacheOwner::StatIndex, k_Bytes))
    {
        return;
    }
    const std::string k_Key = CacheKeyWithSecret(file, secret);
    {
        const std::lock_guard<std::mutex> k_Lock(State().m_StatMu);
        const auto k_Res = State().m_StatIndices.PutTracked(k_Key, std::move(item), k_Bytes);
        RecordPutResult(DaemonCacheOwner::StatIndex, k_Res);
    }
    DaemonTrimCachesIfNeeded(false);
}

// --- 3. Warm Summary & Reach Cache ---

auto DaemonLookupSummaryFile(const Fs::path& file, const Digest& secret) -> std::optional<SummaryFile>
{
    if (!DaemonIsServerProcess())
    {
        return std::nullopt;
    }
    const int64_t k_NowNs = WallNowNs();
    const auto k_CurStat = QueryFileStat(file);
    if (!k_CurStat || !StatCacheTrustworthy(*k_CurStat, k_NowNs))
    {
        return std::nullopt;
    }
    const std::string k_Key = CacheKeyWithSecret(file, secret);
    const std::lock_guard<std::mutex> k_Lock(State().m_SummaryMu);
    bool promoted = false;
    if (auto* entry = State().m_Summaries.Get(k_Key, &promoted))
    {
        if (entry->m_Stat == *k_CurStat && StatCacheTrustworthy(*k_CurStat, entry->m_StoredAtNs))
        {
            const size_t k_EntryBytes = State().m_Summaries.EntryBytes(k_Key);
            RecordHit(DaemonCacheOwner::Summaries, k_EntryBytes, promoted);
            DaemonNoteCacheHit();
            return entry->m_Summary;
        }
    }
    return std::nullopt;
}

void DaemonStoreSummaryFile(const Fs::path& file, const Digest& secret, const SummaryFile& summary)
{
    if (!DaemonIsServerProcess())
    {
        return;
    }
    const auto k_CurStat = QueryFileStat(file);
    if (!k_CurStat)
    {
        return;
    }
    CachedSummaryFile item{*k_CurStat, WallNowNs(), summary};
    const size_t k_Bytes = EstimateSummaryBytes(item.m_Summary);
    if (!ShouldAdmit(DaemonCacheOwner::Summaries, k_Bytes))
    {
        return;
    }
    const std::string k_Key = CacheKeyWithSecret(file, secret);
    {
        const std::lock_guard<std::mutex> k_Lock(State().m_SummaryMu);
        const auto k_Res = State().m_Summaries.PutTracked(k_Key, std::move(item), k_Bytes);
        RecordPutResult(DaemonCacheOwner::Summaries, k_Res);
    }
    DaemonTrimCachesIfNeeded(false);
}

auto DaemonLookupSummaryReach(const Fs::path& file, const Digest& secret) -> std::optional<SummaryReachMap>
{
    if (!DaemonIsServerProcess())
    {
        return std::nullopt;
    }
    const int64_t k_NowNs = WallNowNs();
    const auto k_CurStat = QueryFileStat(file);
    if (!k_CurStat || !StatCacheTrustworthy(*k_CurStat, k_NowNs))
    {
        return std::nullopt;
    }
    const std::string k_Key = CacheKeyWithSecret(file, secret);
    const std::lock_guard<std::mutex> k_Lock(State().m_SummaryMu);
    bool promoted = false;
    if (auto* entry = State().m_Reaches.Get(k_Key, &promoted))
    {
        if (entry->m_Stat == *k_CurStat && StatCacheTrustworthy(*k_CurStat, entry->m_StoredAtNs))
        {
            const size_t k_EntryBytes = State().m_Reaches.EntryBytes(k_Key);
            RecordHit(DaemonCacheOwner::Summaries, k_EntryBytes, promoted);
            DaemonNoteCacheHit();
            return entry->m_Reach;
        }
    }
    return std::nullopt;
}

void DaemonStoreSummaryReach(const Fs::path& file, const Digest& secret, const SummaryReachMap& reach)
{
    if (!DaemonIsServerProcess())
    {
        return;
    }
    const auto k_CurStat = QueryFileStat(file);
    if (!k_CurStat)
    {
        return;
    }
    CachedSummaryReach item{*k_CurStat, WallNowNs(), reach};
    const size_t k_Bytes = EstimateReachBytes(item.m_Reach);
    if (!ShouldAdmit(DaemonCacheOwner::Summaries, k_Bytes))
    {
        return;
    }
    const std::string k_Key = CacheKeyWithSecret(file, secret);
    {
        const std::lock_guard<std::mutex> k_Lock(State().m_SummaryMu);
        const auto k_Res = State().m_Reaches.PutTracked(k_Key, std::move(item), k_Bytes);
        RecordPutResult(DaemonCacheOwner::Summaries, k_Res);
    }
    DaemonTrimCachesIfNeeded(false);
}

// --- 4. Warm Checked Program Cache ---

void DaemonReleaseWarmPin(uint64_t bytes) noexcept
{
    if (bytes == 0)
    {
        return;
    }
    uint64_t curBytes = Counters().m_PinnedBytes.load(std::memory_order_relaxed);
    while (curBytes > 0 && !Counters().m_PinnedBytes.compare_exchange_weak(
                               curBytes, curBytes > bytes ? curBytes - bytes : 0, std::memory_order_relaxed))
    {
    }
    uint64_t curCount = Counters().m_PinnedCount.load(std::memory_order_relaxed);
    while (curCount > 0 &&
           !Counters().m_PinnedCount.compare_exchange_weak(curCount, curCount - 1, std::memory_order_relaxed))
    {
    }
}

auto DaemonAcquireWarmProgram(const std::string& contextKey) -> WarmProgramLease
{
    WarmProgramLease lease;
    lease.m_ContextKey = contextKey;
    if (!DaemonIsServerProcess() || contextKey.empty())
    {
        return lease;
    }
    uint64_t pinnedBytes = 0;
    {
        const std::lock_guard<std::mutex> k_Lock(State().m_ProgramMu);
        const auto k_It = State().m_ProgramGenerations.find(contextKey);
        lease.m_Generation = (k_It != State().m_ProgramGenerations.end()) ? k_It->second : 0;
        const size_t k_TrackedBytes = State().m_Programs.EntryBytes(contextKey);
        if (auto taken = State().m_Programs.Take(contextKey))
        {
            lease.m_Entry = std::move(*taken);
            if (lease.m_Entry)
            {
                const size_t k_Est = k_TrackedBytes > 0 ? k_TrackedBytes : EstimateWarmProgramBytes(*lease.m_Entry);
                pinnedBytes = static_cast<uint64_t>(std::max<size_t>(k_Est, 1));
            }
        }
    }
    if (pinnedBytes > 0)
    {
        Counters().m_PinnedCount.fetch_add(1, std::memory_order_relaxed);
        Counters().m_PinnedBytes.fetch_add(pinnedBytes, std::memory_order_relaxed);
        lease.m_Pin = WarmPinGuard(pinnedBytes);
        RecordHit(DaemonCacheOwner::Programs, static_cast<size_t>(pinnedBytes), false);
    }
    return lease;
}

auto DaemonPublishWarmProgram(WarmProgramLease&& lease) -> bool
{
    lease.m_Pin.Release();
    if (!DaemonIsServerProcess() || !lease.m_Entry || !lease.m_Entry->m_Program || lease.m_ContextKey.empty() ||
        DaemonIsRequestCancelled())
    {
        lease.m_Entry.reset();
        return false;
    }
    {
        const std::lock_guard<std::mutex> k_Lock(State().m_ProgramMu);
        const auto k_It = State().m_ProgramGenerations.find(lease.m_ContextKey);
        const uint64_t k_CurGen = (k_It != State().m_ProgramGenerations.end()) ? k_It->second : 0;
        if (k_CurGen != lease.m_Generation)
        {
            Counters().m_StalePublishSuppressed.fetch_add(1, std::memory_order_relaxed);
            lease.m_Entry.reset();
            return false;
        }
    }
    const size_t k_Bytes = EstimateWarmProgramBytes(*lease.m_Entry);
    if (!ShouldAdmit(DaemonCacheOwner::Programs, k_Bytes))
    {
        lease.m_Entry.reset();
        return false;
    }
    bool admitted = false;
    {
        const std::lock_guard<std::mutex> k_Lock(State().m_ProgramMu);
        const auto k_It = State().m_ProgramGenerations.find(lease.m_ContextKey);
        const uint64_t k_CurGen = (k_It != State().m_ProgramGenerations.end()) ? k_It->second : 0;
        if (k_CurGen != lease.m_Generation)
        {
            Counters().m_StalePublishSuppressed.fetch_add(1, std::memory_order_relaxed);
            lease.m_Entry.reset();
            return false;
        }
        if (DaemonIsRequestCancelled())
        {
            lease.m_Entry.reset();
            return false;
        }
        const uint64_t k_NextGen = k_CurGen + 1;
        lease.m_Entry->m_Generation = k_NextGen;
        const std::string k_Key = lease.m_ContextKey;
        const auto k_Res = State().m_Programs.PutTracked(k_Key, std::move(lease.m_Entry), k_Bytes);
        RecordPutResult(DaemonCacheOwner::Programs, k_Res);
        admitted = k_Res.m_Admitted;
        if (admitted)
        {
            State().m_ProgramGenerations[k_Key] = k_NextGen;
            PruneGenerationsLocked(k_Key);
        }
    }
    DaemonTrimCachesIfNeeded(false);
    return admitted;
}

auto DaemonTakeWarmProgram(const std::string& contextKey) -> std::unique_ptr<WarmProgramEntry>
{
    if (!DaemonIsServerProcess())
    {
        return nullptr;
    }
    const std::lock_guard<std::mutex> k_Lock(State().m_ProgramMu);
    if (auto taken = State().m_Programs.Take(contextKey))
    {
        return std::move(*taken);
    }
    return nullptr;
}

void DaemonStoreWarmProgram(std::unique_ptr<WarmProgramEntry> entry)
{
    if (!DaemonIsServerProcess() || !entry || !entry->m_Program || entry->m_ContextKey.empty())
    {
        return;
    }
    WarmProgramLease lease;
    lease.m_ContextKey = entry->m_ContextKey;
    {
        const std::lock_guard<std::mutex> k_Lock(State().m_ProgramMu);
        const auto k_It = State().m_ProgramGenerations.find(lease.m_ContextKey);
        lease.m_Generation = (k_It != State().m_ProgramGenerations.end()) ? k_It->second : 0;
    }
    lease.m_Entry = std::move(entry);
    (void)DaemonPublishWarmProgram(std::move(lease));
}

// --- 5. In-memory Decoded Snapshot Cache (`std.agnimod` & `.agnipkgmod`) ---

auto DaemonLookupStdSnapshot(const Digest& secret, const Digest& expectedContextDigest, const Digest& contentMac,
                             size_t byteSize) -> std::optional<StdSnapshot>
{
    if (!DaemonIsServerProcess())
    {
        return std::nullopt;
    }
    const std::string k_Key = StdSnapshotMemKey(secret, expectedContextDigest, contentMac, byteSize);
    std::shared_ptr<const StdSnapshot> hitSnap;
    bool promoted = false;
    size_t entryBytes = 0;
    {
        const std::lock_guard<std::mutex> k_Lock(State().m_SnapshotMu);
        if (const auto* entry = State().m_StdSnapshots.Get(k_Key, &promoted))
        {
            entryBytes = State().m_StdSnapshots.EntryBytes(k_Key);
            hitSnap = entry->m_Snapshot;
        }
    }
    if (hitSnap)
    {
        const uint64_t k_Hits = Counters().m_SnapshotMemHitCount.fetch_add(1, std::memory_order_relaxed) + 1;
        RecordHit(DaemonCacheOwner::Snapshots, entryBytes, promoted);
        DaemonNoteCacheHit();
        TraceSnapshotLine("daemon-snapshot hit kind=std bytes=" + std::to_string(byteSize) +
                          " daemon_snapshot_mem_hit=" + std::to_string(k_Hits));
        return *hitSnap;
    }
    const uint64_t k_Misses = Counters().m_SnapshotMemMissCount.fetch_add(1, std::memory_order_relaxed) + 1;
    TraceSnapshotLine("daemon-snapshot miss kind=std reason=not_cached misses=" + std::to_string(k_Misses));
    return std::nullopt;
}

void DaemonStoreStdSnapshot(const Digest& secret, const Digest& expectedContextDigest, const Digest& contentMac,
                            size_t byteSize, const StdSnapshot& snapshot)
{
    if (!DaemonIsServerProcess())
    {
        return;
    }
    const std::string k_Key = StdSnapshotMemKey(secret, expectedContextDigest, contentMac, byteSize);
    const size_t k_EstBytes = EstimateStdSnapshotBytes(snapshot);
    if (!ShouldAdmit(DaemonCacheOwner::Snapshots, k_EstBytes))
    {
        return;
    }
    CachedStdSnapshot item;
    item.m_Snapshot = std::make_shared<const StdSnapshot>(snapshot);
    {
        const std::lock_guard<std::mutex> k_Lock(State().m_SnapshotMu);
        const auto k_Res = State().m_StdSnapshots.PutTracked(k_Key, std::move(item), k_EstBytes);
        RecordPutResult(DaemonCacheOwner::Snapshots, k_Res);
    }
    DaemonTrimCachesIfNeeded(false);
    TraceSnapshotLine("daemon-snapshot store kind=std bytes=" + std::to_string(k_EstBytes));
}

auto DaemonLookupPackageSnapshot(const Fs::path& file, const Digest& secret, std::string_view expectedPackageId,
                                 const Digest& expectedContextDigest, size_t maxBytes, PackageSnapshotLookup& out)
    -> bool
{
    out = PackageSnapshotLookup{};
    if (!DaemonIsServerProcess())
    {
        return false;
    }
    std::error_code ec;
    const Fs::path k_Canon = Fs::weakly_canonical(file, ec);
    const Fs::path& keyPath = ec ? file : k_Canon;
    const auto k_CurStat = QueryFileStat(keyPath);
    if (!k_CurStat)
    {
        return false;
    }
    out.m_Stat = *k_CurStat;
    if (k_CurStat->m_Size > maxBytes)
    {
        return false;
    }
    const std::string k_Key = PkgSnapshotMemKey(keyPath, secret, expectedPackageId, expectedContextDigest);

    CachedPackageSnapshot cached;
    bool found = false;
    bool statExact = false;
    bool promoted = false;
    size_t entryBytes = 0;
    std::string missReason = "not_cached";
    {
        const std::lock_guard<std::mutex> k_Lock(State().m_SnapshotMu);
        if (const auto* entry = State().m_PkgSnapshots.Get(k_Key, &promoted))
        {
            entryBytes = State().m_PkgSnapshots.EntryBytes(k_Key);
            if (entry->m_Stat == *k_CurStat)
            {
                cached = *entry;
                found = true;
                statExact = true;
            }
            else if (entry->m_Stat.m_Size == k_CurStat->m_Size)
            {
                cached = *entry;
                found = true;
                statExact = false;
            }
            else
            {
                State().m_PkgSnapshots.Erase(k_Key);
                missReason = "size_changed";
            }
        }
    }
    if (!found || !cached.m_Snapshot)
    {
        const uint64_t k_Misses = Counters().m_SnapshotMemMissCount.fetch_add(1, std::memory_order_relaxed) + 1;
        TraceSnapshotLine("daemon-snapshot miss kind=pkg path=" + keyPath.generic_string() + " reason=" + missReason +
                          " misses=" + std::to_string(k_Misses));
        return false;
    }

    const int64_t k_NowNs = WallNowNs();
    if (statExact && StatOutsideRacyWindow(*k_CurStat, cached.m_StoredAtNs) &&
        StatOutsideRacyWindow(*k_CurStat, k_NowNs))
    {
        const uint64_t k_Hits = Counters().m_SnapshotMemHitCount.fetch_add(1, std::memory_order_relaxed) + 1;
        RecordHit(DaemonCacheOwner::Snapshots, entryBytes, promoted);
        DaemonNoteCacheHit();
        TraceSnapshotLine("daemon-snapshot hit kind=pkg path=" + keyPath.generic_string() +
                          " fast_stat=1 daemon_snapshot_mem_hit=" + std::to_string(k_Hits));
        out.m_Hit = true;
        out.m_Snapshot = *cached.m_Snapshot;
        return true;
    }

    // Inside the 2-second racily-clean window or mtime/ctime touched with same
    // size: read once and verify exact BLAKE3 content digest before trusting
    // cache.
    auto raw = ReadRegularCacheFile(keyPath, "package snapshot file", maxBytes);
    const auto k_PostStat = QueryFileStat(keyPath);
    if (!raw)
    {
        const std::lock_guard<std::mutex> k_Lock(State().m_SnapshotMu);
        State().m_PkgSnapshots.Erase(k_Key);
        return false;
    }
    const Digest k_DiskDigest = HashBytes(*raw);
    if (DigestEqual(k_DiskDigest, cached.m_ContentDigest))
    {
        if (k_PostStat && *k_PostStat == *k_CurStat)
        {
            const std::lock_guard<std::mutex> k_Lock(State().m_SnapshotMu);
            if (auto* entry = State().m_PkgSnapshots.Get(k_Key))
            {
                if (DigestEqual(entry->m_ContentDigest, k_DiskDigest))
                {
                    entry->m_Stat = *k_CurStat;
                    entry->m_StoredAtNs = k_NowNs;
                }
            }
        }
        const uint64_t k_Hits = Counters().m_SnapshotMemHitCount.fetch_add(1, std::memory_order_relaxed) + 1;
        RecordHit(DaemonCacheOwner::Snapshots, entryBytes, promoted);
        DaemonNoteCacheHit();
        TraceSnapshotLine("daemon-snapshot hit kind=pkg path=" + keyPath.generic_string() +
                          " fast_stat=0 daemon_snapshot_mem_hit=" + std::to_string(k_Hits));
        out.m_Hit = true;
        out.m_Snapshot = *cached.m_Snapshot;
        return true;
    }

    // File bytes changed: invalidate stale entry immediately and pass fresh bytes
    // to caller.
    {
        const std::lock_guard<std::mutex> k_Lock(State().m_SnapshotMu);
        if (const auto* entry = State().m_PkgSnapshots.Get(k_Key))
        {
            if (DigestEqual(entry->m_ContentDigest, cached.m_ContentDigest))
            {
                State().m_PkgSnapshots.Erase(k_Key);
            }
        }
    }
    const uint64_t k_Misses = Counters().m_SnapshotMemMissCount.fetch_add(1, std::memory_order_relaxed) + 1;
    TraceSnapshotLine("daemon-snapshot miss kind=pkg path=" + keyPath.generic_string() +
                      " reason=content_changed misses=" + std::to_string(k_Misses));
    out.m_Stat = (k_PostStat && *k_PostStat == *k_CurStat) ? k_PostStat : std::nullopt;
    out.m_FreshBytes = std::move(*raw);
    out.m_FreshDigest = k_DiskDigest;
    return false;
}

void DaemonStorePackageSnapshot(const Fs::path& file, const Digest& secret, std::string_view expectedPackageId,
                                const Digest& expectedContextDigest, const FileStatMeta& stat,
                                const Digest& contentDigest, const PackageSnapshot& snapshot)
{
    if (!DaemonIsServerProcess())
    {
        return;
    }
    std::error_code ec;
    const Fs::path k_Canon = Fs::weakly_canonical(file, ec);
    const Fs::path& keyPath = ec ? file : k_Canon;
    const auto k_StAfter = QueryFileStat(keyPath);
    if (!k_StAfter || *k_StAfter != stat)
    {
        return;
    }
    const std::string k_Key = PkgSnapshotMemKey(keyPath, secret, expectedPackageId, expectedContextDigest);
    const size_t k_EstBytes = EstimatePackageSnapshotBytes(snapshot);
    if (!ShouldAdmit(DaemonCacheOwner::Snapshots, k_EstBytes))
    {
        return;
    }
    CachedPackageSnapshot item;
    item.m_Stat = stat;
    item.m_StoredAtNs = WallNowNs();
    item.m_ContentDigest = contentDigest;
    item.m_Snapshot = std::make_shared<const PackageSnapshot>(snapshot);
    {
        const std::lock_guard<std::mutex> k_Lock(State().m_SnapshotMu);
        const auto k_Res = State().m_PkgSnapshots.PutTracked(k_Key, std::move(item), k_EstBytes);
        RecordPutResult(DaemonCacheOwner::Snapshots, k_Res);
    }
    DaemonTrimCachesIfNeeded(false);
    TraceSnapshotLine("daemon-snapshot store kind=pkg path=" + keyPath.generic_string() +
                      " bytes=" + std::to_string(k_EstBytes));
}

auto DaemonSnapshotMemHitCount() noexcept -> uint64_t
{
    return Counters().m_SnapshotMemHitCount.load(std::memory_order_relaxed);
}

auto DaemonSnapshotMemMissCount() noexcept -> uint64_t
{
    return Counters().m_SnapshotMemMissCount.load(std::memory_order_relaxed);
}

void DaemonResetSnapshotMemCounts() noexcept
{
    Counters().m_SnapshotMemHitCount.store(0, std::memory_order_relaxed);
    Counters().m_SnapshotMemMissCount.store(0, std::memory_order_relaxed);
}

// --- Management & stats ---

void DaemonNoteCacheHit() noexcept
{
    Counters().m_RequestHit.store(true, std::memory_order_relaxed);
}

auto DaemonConsumeCacheHit() noexcept -> bool
{
    return Counters().m_RequestHit.exchange(false, std::memory_order_acq_rel);
}

auto DaemonCacheTotalEntries() -> uint64_t
{
    uint64_t total = 0;
    {
        const std::lock_guard<std::mutex> k_Lock(State().m_SourcesMu);
        total += State().m_Sources.Size();
    }
    {
        const std::lock_guard<std::mutex> k_Lock(State().m_StatMu);
        total += State().m_StatIndices.Size();
    }
    {
        const std::lock_guard<std::mutex> k_Lock(State().m_SummaryMu);
        total += State().m_Summaries.Size() + State().m_Reaches.Size();
    }
    {
        const std::lock_guard<std::mutex> k_Lock(State().m_ProgramMu);
        total += State().m_Programs.Size();
    }
    {
        const std::lock_guard<std::mutex> k_Lock(State().m_SnapshotMu);
        total += State().m_StdSnapshots.Size() + State().m_PkgSnapshots.Size();
    }
    return total;
}

void DaemonRegisterExtraEvictHook(DaemonExtraEvictHook hook)
{
    if (!hook)
    {
        return;
    }
    const std::lock_guard<std::mutex> k_Lock(State().m_HooksMu);
    State().m_ExtraEvictHooks.push_back(hook);
}

void DaemonRegisterExtraStatsHook(DaemonCacheOwner owner, DaemonExtraStatsHook hook)
{
    if (!hook || OwnerIdx(owner) >= k_OwnerCount)
    {
        return;
    }
    const std::lock_guard<std::mutex> k_Lock(State().m_HooksMu);
    State().m_ExtraStatsHooks.push_back({owner, hook});
}

void DaemonConfigureBudget(const DaemonBudgetConfig& config)
{
    {
        auto& st = State();
        const std::lock_guard<std::mutex> k_Lock(st.m_BudgetMu);
        st.m_BudgetConfig = config;
        st.m_BudgetInitialized = true;
    }
    if (config.m_Mode == DaemonBudgetMode::Enforce)
    {
        DaemonTrimCachesIfNeeded(false);
    }
}

void DaemonRefreshBudgetFromEnv(std::optional<std::string_view> profileOverride,
                                std::optional<uint64_t> explicitBytesOverride)
{
    DaemonConfigureBudget(ResolveDaemonBudgetConfig(profileOverride, explicitBytesOverride));
}

auto DaemonGetBudgetSnapshot() -> DaemonBudgetSnapshot
{
    DaemonBudgetSnapshot snap;
    snap.m_Config = CurrentBudgetConfig();
    {
        const std::lock_guard<std::mutex> k_Lock(State().m_SourcesMu);
        auto& o = snap.m_Owners[OwnerIdx(DaemonCacheOwner::Sources)];
        o.m_Entries += static_cast<uint64_t>(State().m_Sources.Size());
        o.m_RetainedBytes += static_cast<uint64_t>(State().m_Sources.TotalBytes());
    }
    {
        const std::lock_guard<std::mutex> k_Lock(State().m_StatMu);
        auto& o = snap.m_Owners[OwnerIdx(DaemonCacheOwner::StatIndex)];
        o.m_Entries += static_cast<uint64_t>(State().m_StatIndices.Size());
        o.m_RetainedBytes += static_cast<uint64_t>(State().m_StatIndices.TotalBytes());
    }
    {
        const std::lock_guard<std::mutex> k_Lock(State().m_SummaryMu);
        auto& o = snap.m_Owners[OwnerIdx(DaemonCacheOwner::Summaries)];
        o.m_Entries += static_cast<uint64_t>(State().m_Summaries.Size() + State().m_Reaches.Size());
        o.m_RetainedBytes += static_cast<uint64_t>(State().m_Summaries.TotalBytes() + State().m_Reaches.TotalBytes());
    }
    {
        const std::lock_guard<std::mutex> k_Lock(State().m_ProgramMu);
        auto& o = snap.m_Owners[OwnerIdx(DaemonCacheOwner::Programs)];
        o.m_Entries += static_cast<uint64_t>(State().m_Programs.Size());
        o.m_RetainedBytes += static_cast<uint64_t>(State().m_Programs.TotalBytes());
    }
    {
        const std::lock_guard<std::mutex> k_Lock(State().m_SnapshotMu);
        auto& o = snap.m_Owners[OwnerIdx(DaemonCacheOwner::Snapshots)];
        o.m_Entries += static_cast<uint64_t>(State().m_StdSnapshots.Size() + State().m_PkgSnapshots.Size());
        o.m_RetainedBytes +=
            static_cast<uint64_t>(State().m_StdSnapshots.TotalBytes() + State().m_PkgSnapshots.TotalBytes());
    }
    std::array<std::pair<uint64_t, uint64_t>, k_OwnerCount> extra{};
    (void)CollectExtraStats(extra);
    for (size_t i = 0; i < k_OwnerCount; ++i)
    {
        auto& o = snap.m_Owners[i];
        o.m_Entries += extra[i].first;
        o.m_RetainedBytes += extra[i].second;
        const auto& c = Counters().m_Owners[i];
        o.m_Admissions = c.m_Admissions.load(std::memory_order_relaxed);
        o.m_Promotions = c.m_Promotions.load(std::memory_order_relaxed);
        o.m_Reuses = c.m_Reuses.load(std::memory_order_relaxed);
        o.m_Evictions = c.m_Evictions.load(std::memory_order_relaxed);
        o.m_AdmitBlocked = c.m_AdmitBlocked.load(std::memory_order_relaxed);
        o.m_BytesEvicted = c.m_BytesEvicted.load(std::memory_order_relaxed);
        o.m_BytesSaved = c.m_BytesSaved.load(std::memory_order_relaxed);
        snap.m_RetainedBytes += o.m_RetainedBytes;
        snap.m_TotalAdmissions += o.m_Admissions;
        snap.m_TotalPromotions += o.m_Promotions;
        snap.m_TotalReuses += o.m_Reuses;
        snap.m_TotalEvictions += o.m_Evictions;
        snap.m_TotalAdmitBlocked += o.m_AdmitBlocked;
        snap.m_TotalBytesEvicted += o.m_BytesEvicted;
        snap.m_TotalBytesSaved += o.m_BytesSaved;
    }
    snap.m_PinnedBytes = Counters().m_PinnedBytes.load(std::memory_order_relaxed);
    snap.m_PinnedCount = Counters().m_PinnedCount.load(std::memory_order_relaxed);
    snap.m_TransientBytes = Counters().m_TransientBytes.load(std::memory_order_relaxed);
    snap.m_PeakTransientBytes = Counters().m_PeakTransientBytes.load(std::memory_order_relaxed);
    snap.m_ObservedRssBytes = DaemonCurrentRssMib() << 20U;
    snap.m_Trims = Counters().m_Trims.load(std::memory_order_relaxed);
    snap.m_StalePublishSuppressed = Counters().m_StalePublishSuppressed.load(std::memory_order_relaxed);
    snap.m_Cancellations = Counters().m_Cancellations.load(std::memory_order_relaxed);
    return snap;
}

void DaemonTrimCachesIfNeeded(bool forceToLowWatermark)
{
    const DaemonBudgetConfig k_Cfg = CurrentBudgetConfig();
    if (k_Cfg.m_Mode != DaemonBudgetMode::Enforce)
    {
        return;
    }
    const uint64_t k_Threshold = forceToLowWatermark ? k_Cfg.m_LowWatermarkBytes : k_Cfg.m_HighWatermarkBytes;
    const uint64_t k_Retained = CurrentRetainedBytes();
    const uint64_t k_Pinned = Counters().m_PinnedBytes.load(std::memory_order_relaxed);
    const uint64_t k_Used = k_Retained > std::numeric_limits<uint64_t>::max() - k_Pinned
                                ? std::numeric_limits<uint64_t>::max()
                                : k_Retained + k_Pinned;
    if (k_Used <= k_Threshold)
    {
        return;
    }
    TrimToTargetBytes(k_Cfg, k_Cfg.m_LowWatermarkBytes);
}

void DaemonNoteTransientBytes(uint64_t bytes) noexcept
{
    const uint64_t k_Cur = Counters().m_TransientBytes.fetch_add(bytes, std::memory_order_relaxed) + bytes;
    uint64_t peak = Counters().m_PeakTransientBytes.load(std::memory_order_relaxed);
    while (k_Cur > peak &&
           !Counters().m_PeakTransientBytes.compare_exchange_weak(peak, k_Cur, std::memory_order_relaxed))
    {
    }
}

void DaemonClearTransientBytes() noexcept
{
    Counters().m_TransientBytes.store(0, std::memory_order_relaxed);
}

void DaemonNoteRequestCancelled() noexcept
{
    if (!Counters().m_RequestCancelled.exchange(true, std::memory_order_acq_rel))
    {
        Counters().m_Cancellations.fetch_add(1, std::memory_order_relaxed);
    }
}

auto DaemonIsRequestCancelled() noexcept -> bool
{
    return Counters().m_RequestCancelled.load(std::memory_order_acquire);
}

void DaemonSetRequestCancelled(bool cancelled) noexcept
{
    if (cancelled)
    {
        DaemonNoteRequestCancelled();
    }
    else
    {
        Counters().m_RequestCancelled.store(false, std::memory_order_release);
    }
}

auto DaemonCheckCancelStage(std::string_view stage) -> bool
{
    if (!DaemonIsServerProcess())
    {
        return false;
    }
    if (DaemonIsRequestCancelled())
    {
        return true;
    }
    const auto k_Val = TryEnvironmentValue("AGNI_INTERNAL_DAEMON_CANCEL_STAGE");
    if (k_Val && *k_Val && **k_Val == stage)
    {
        DaemonNoteRequestCancelled();
        return true;
    }
    return false;
}

auto DaemonIsOwnerRetentionEnabled(DaemonCacheOwner owner) -> bool
{
    const DaemonBudgetConfig k_Cfg = CurrentBudgetConfig();
    return k_Cfg.m_Mode != DaemonBudgetMode::Off && !k_Cfg.IsOwnerDisabled(owner);
}

void DaemonCacheEvictAll()
{
    std::array<std::pair<uint64_t, uint64_t>, k_OwnerCount> extraBefore{};
    (void)CollectExtraStats(extraBefore);
    {
        const std::lock_guard<std::mutex> k_Lock(State().m_SourcesMu);
        RecordEviction(DaemonCacheOwner::Sources, static_cast<uint64_t>(State().m_Sources.Size()),
                       static_cast<uint64_t>(State().m_Sources.TotalBytes()));
        State().m_Sources.Clear();
    }
    {
        const std::lock_guard<std::mutex> k_Lock(State().m_StatMu);
        RecordEviction(DaemonCacheOwner::StatIndex, static_cast<uint64_t>(State().m_StatIndices.Size()),
                       static_cast<uint64_t>(State().m_StatIndices.TotalBytes()));
        State().m_StatIndices.Clear();
    }
    {
        const std::lock_guard<std::mutex> k_Lock(State().m_SummaryMu);
        RecordEviction(DaemonCacheOwner::Summaries,
                       static_cast<uint64_t>(State().m_Summaries.Size() + State().m_Reaches.Size()),
                       static_cast<uint64_t>(State().m_Summaries.TotalBytes() + State().m_Reaches.TotalBytes()));
        State().m_Summaries.Clear();
        State().m_Reaches.Clear();
    }
    {
        const std::lock_guard<std::mutex> k_Lock(State().m_ProgramMu);
        RecordEviction(DaemonCacheOwner::Programs, static_cast<uint64_t>(State().m_Programs.Size()),
                       static_cast<uint64_t>(State().m_Programs.TotalBytes()));
        State().m_Programs.Clear();
        for (auto& [k_Key, gen] : State().m_ProgramGenerations)
        {
            (void)k_Key;
            ++gen;
        }
    }
    {
        const std::lock_guard<std::mutex> k_Lock(State().m_SnapshotMu);
        RecordEviction(
            DaemonCacheOwner::Snapshots,
            static_cast<uint64_t>(State().m_StdSnapshots.Size() + State().m_PkgSnapshots.Size()),
            static_cast<uint64_t>(State().m_StdSnapshots.TotalBytes() + State().m_PkgSnapshots.TotalBytes()));
        State().m_StdSnapshots.Clear();
        State().m_PkgSnapshots.Clear();
    }
    InvokeExtraEvictHooks(extraBefore);
}

} // namespace Agni
