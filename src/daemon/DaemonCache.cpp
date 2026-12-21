#include "daemon/DaemonCache.hpp"

#include <array>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <iostream>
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
#include "daemon.hpp"
#include "daemon/FileClock.hpp"
#include "daemon/Lru.hpp"
#include "daemon/MetadataCache.hpp"
#include "daemon/ModuleCache.hpp"
#include "daemon/SnapshotCache.hpp"
#include "daemon/WarmProgram.hpp"
#include "model/BodySummary.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"
#include "partition/Reachability.hpp"
#include "platform/Environment.hpp"
#include "platform/FileStat.hpp"
#include "platform/Files.hpp"
#include "source/ExportRoute.hpp"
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

auto EstimateSummaryBytes(const SummaryFile& file) -> size_t
{
    size_t total = 64;
    for (const auto& u : file.m_Units)
    {
        total += sizeof(UnitSummary) + u.m_Deps.size() * sizeof(Digest);
        for (const auto& f : u.m_Functions)
        {
            total += sizeof(SummaryFunction) + f.m_Name.size() + f.m_Replaces.size() / 8 + 16;
        }
    }
    return total;
}

auto EstimateReachBytes(const SummaryReachMap& map) -> size_t
{
    size_t total = 64;
    for (const auto& [k_Uk, k_Fns] : map.m_Units)
    {
        total += k_Uk.size() + 64;
        for (const auto& [k_Fk, k_Fr] : k_Fns)
        {
            total += k_Fk.size() + k_Fr.m_LinkName.size() + sizeof(SummaryFunctionReach) + 64;
            for (const auto& c : k_Fr.m_Callees)
            {
                total += c.size() + 24;
            }
            for (const auto& t : k_Fr.m_NominalTypes)
            {
                total += t.size() + 24;
            }
        }
    }
    return total;
}

auto EstimateWarmProgramBytes(const WarmProgramEntry& entry) -> size_t
{
    size_t total = sizeof(WarmProgramEntry) + 4096;
    if (entry.m_Program)
    {
        for (const auto& u : entry.m_Program->m_Units)
        {
            // Heuristic: checked AST + tables are roughly ~12x source size.
            total += u->m_Source ? (u->m_Source->m_Text.size() * 12 + 4096) : 4096;
        }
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

    std::mutex m_SnapshotMu;
    // Bounded decoded snapshot caches for `std.cxmod` (16 entries / 64 MiB) and
    // `.cxpkgmod` (48 entries / 64 MiB) so warm daemon requests reuse decoded
    // tables without disk re-parse.
    DaemonLru<std::string, CachedStdSnapshot> m_StdSnapshots{16, size_t{64} << 20U};
    DaemonLru<std::string, CachedPackageSnapshot> m_PkgSnapshots{48, size_t{64} << 20U};

    std::mutex m_HooksMu;
    std::vector<DaemonExtraEvictHook> m_ExtraEvictHooks;
};

struct CacheCounters
{
    std::atomic<bool> m_RequestHit{false};
    std::atomic<uint64_t> m_AstReuseCount{0};
    std::atomic<uint64_t> m_AstMissCount{0};
    std::atomic<uint64_t> m_AstCorruptFallbackCount{0};
    std::atomic<uint64_t> m_SnapshotMemHitCount{0};
    std::atomic<uint64_t> m_SnapshotMemMissCount{0};
    std::mutex m_AstTraceMu;
};

auto Counters() noexcept -> CacheCounters&
{
    static CacheCounters instance;
    return instance;
}

auto AstTraceEnabled() -> bool
{
    if (!daemon_is_server_process())
    {
        return false;
    }
    const auto k_V = TryAgniEnv("DAEMON_AST_TRACE");
    return k_V && *k_V == "1";
}

auto SnapshotTraceEnabled() -> bool
{
    if (!daemon_is_server_process())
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
    if (!daemon_is_server_process())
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
    if (!daemon_is_server_process() || !source.m_Diagnostics.empty() || !source.m_Warnings.empty())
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
    {
        const std::lock_guard<std::mutex> k_Lock(State().m_SourcesMu);
        State().m_Sources.Put(canonicalPath.generic_string(), std::move(entry), k_Bytes);
    }
    if (k_HasAst)
    {
        TraceAstLine("daemon-ast store path=" + canonicalPath.generic_string() +
                     " bytes=" + std::to_string(k_AstBytes) + " nodes=" + std::to_string(nodeCount));
    }
}
} // namespace

auto DaemonLookupModuleAst(const Fs::path& canonicalPath, size_t sourceLimit, ModuleAstLookup& out) -> bool
{
    out = ModuleAstLookup{};
    if (!daemon_is_server_process())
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
    std::string missReason = "not_cached";
    {
        const std::lock_guard<std::mutex> k_Lock(State().m_SourcesMu);
        if (const auto* entry = State().m_Sources.Get(k_Key))
        {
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
    if (!daemon_is_server_process() || !source.m_Diagnostics.empty() || !source.m_Warnings.empty())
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
    if (!daemon_is_server_process())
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
    if (const auto* entry = State().m_StatIndices.Get(k_Key))
    {
        if (entry->m_Stat == *k_CurStat && StatCacheTrustworthy(*k_CurStat, entry->m_StoredAtNs))
        {
            out = entry->m_Entries;
            DaemonNoteCacheHit();
            return true;
        }
    }
    return false;
}

void DaemonStoreStatIndex(const Fs::path& file, const Digest& secret,
                          const std::unordered_map<std::string, StatIndexEntry>& entries)
{
    if (!daemon_is_server_process())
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
    const std::string k_Key = CacheKeyWithSecret(file, secret);
    const std::lock_guard<std::mutex> k_Lock(State().m_StatMu);
    State().m_StatIndices.Put(k_Key, std::move(item), k_Bytes);
}

// --- 3. Warm Summary & Reach Cache ---

auto DaemonLookupSummaryFile(const Fs::path& file, const Digest& secret) -> std::optional<SummaryFile>
{
    if (!daemon_is_server_process())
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
    if (auto* entry = State().m_Summaries.Get(k_Key))
    {
        if (entry->m_Stat == *k_CurStat && StatCacheTrustworthy(*k_CurStat, entry->m_StoredAtNs))
        {
            DaemonNoteCacheHit();
            return entry->m_Summary;
        }
    }
    return std::nullopt;
}

void DaemonStoreSummaryFile(const Fs::path& file, const Digest& secret, const SummaryFile& summary)
{
    if (!daemon_is_server_process())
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
    const std::string k_Key = CacheKeyWithSecret(file, secret);
    const std::lock_guard<std::mutex> k_Lock(State().m_SummaryMu);
    State().m_Summaries.Put(k_Key, std::move(item), k_Bytes);
}

auto DaemonLookupSummaryReach(const Fs::path& file, const Digest& secret) -> std::optional<SummaryReachMap>
{
    if (!daemon_is_server_process())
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
    if (auto* entry = State().m_Reaches.Get(k_Key))
    {
        if (entry->m_Stat == *k_CurStat && StatCacheTrustworthy(*k_CurStat, entry->m_StoredAtNs))
        {
            DaemonNoteCacheHit();
            return entry->m_Reach;
        }
    }
    return std::nullopt;
}

void DaemonStoreSummaryReach(const Fs::path& file, const Digest& secret, const SummaryReachMap& reach)
{
    if (!daemon_is_server_process())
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
    const std::string k_Key = CacheKeyWithSecret(file, secret);
    const std::lock_guard<std::mutex> k_Lock(State().m_SummaryMu);
    State().m_Reaches.Put(k_Key, std::move(item), k_Bytes);
}

// --- 4. Warm Checked Program Cache ---

auto DaemonTakeWarmProgram(const std::string& contextKey) -> std::unique_ptr<WarmProgramEntry>
{
    if (!daemon_is_server_process())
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
    if (!daemon_is_server_process() || !entry || !entry->m_Program || entry->m_ContextKey.empty())
    {
        return;
    }
    const size_t k_Bytes = EstimateWarmProgramBytes(*entry);
    const std::string k_Key = entry->m_ContextKey;
    const std::lock_guard<std::mutex> k_Lock(State().m_ProgramMu);
    State().m_Programs.Put(k_Key, std::move(entry), k_Bytes);
}

// --- 5. In-memory Decoded Snapshot Cache (`std.cxmod` & `.cxpkgmod`) ---

auto DaemonLookupStdSnapshot(const Digest& secret, const Digest& expectedContextDigest, const Digest& contentMac,
                             size_t byteSize) -> std::optional<StdSnapshot>
{
    if (!daemon_is_server_process())
    {
        return std::nullopt;
    }
    const std::string k_Key = StdSnapshotMemKey(secret, expectedContextDigest, contentMac, byteSize);
    std::shared_ptr<const StdSnapshot> hitSnap;
    {
        const std::lock_guard<std::mutex> k_Lock(State().m_SnapshotMu);
        if (const auto* entry = State().m_StdSnapshots.Get(k_Key))
        {
            hitSnap = entry->m_Snapshot;
        }
    }
    if (hitSnap)
    {
        const uint64_t k_Hits = Counters().m_SnapshotMemHitCount.fetch_add(1, std::memory_order_relaxed) + 1;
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
    if (!daemon_is_server_process())
    {
        return;
    }
    const std::string k_Key = StdSnapshotMemKey(secret, expectedContextDigest, contentMac, byteSize);
    const size_t k_EstBytes = EstimateStdSnapshotBytes(snapshot);
    CachedStdSnapshot item;
    item.m_Snapshot = std::make_shared<const StdSnapshot>(snapshot);
    {
        const std::lock_guard<std::mutex> k_Lock(State().m_SnapshotMu);
        State().m_StdSnapshots.Put(k_Key, std::move(item), k_EstBytes);
    }
    TraceSnapshotLine("daemon-snapshot store kind=std bytes=" + std::to_string(k_EstBytes));
}

auto DaemonLookupPackageSnapshot(const Fs::path& file, const Digest& secret, std::string_view expectedPackageId,
                                 const Digest& expectedContextDigest, size_t maxBytes, PackageSnapshotLookup& out)
    -> bool
{
    out = PackageSnapshotLookup{};
    if (!daemon_is_server_process())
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
    std::string missReason = "not_cached";
    {
        const std::lock_guard<std::mutex> k_Lock(State().m_SnapshotMu);
        if (const auto* entry = State().m_PkgSnapshots.Get(k_Key))
        {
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
    if (!daemon_is_server_process())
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
    CachedPackageSnapshot item;
    item.m_Stat = stat;
    item.m_StoredAtNs = WallNowNs();
    item.m_ContentDigest = contentDigest;
    item.m_Snapshot = std::make_shared<const PackageSnapshot>(snapshot);
    {
        const std::lock_guard<std::mutex> k_Lock(State().m_SnapshotMu);
        State().m_PkgSnapshots.Put(k_Key, std::move(item), k_EstBytes);
    }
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

void DaemonCacheEvictAll()
{
    {
        const std::lock_guard<std::mutex> k_Lock(State().m_SourcesMu);
        State().m_Sources.Clear();
    }
    {
        const std::lock_guard<std::mutex> k_Lock(State().m_StatMu);
        State().m_StatIndices.Clear();
    }
    {
        const std::lock_guard<std::mutex> k_Lock(State().m_SummaryMu);
        State().m_Summaries.Clear();
        State().m_Reaches.Clear();
    }
    {
        const std::lock_guard<std::mutex> k_Lock(State().m_ProgramMu);
        State().m_Programs.Clear();
    }
    {
        const std::lock_guard<std::mutex> k_Lock(State().m_SnapshotMu);
        State().m_StdSnapshots.Clear();
        State().m_PkgSnapshots.Clear();
    }
    std::vector<DaemonExtraEvictHook> hooks;
    {
        const std::lock_guard<std::mutex> k_Lock(State().m_HooksMu);
        hooks = State().m_ExtraEvictHooks;
    }
    for (const auto k_Hook : hooks)
    {
        k_Hook();
    }
}

} // namespace Agni
