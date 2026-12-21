#include "daemon/DaemonCache.hpp"

#include <atomic>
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

namespace Agni {

namespace fs = std::filesystem;

using daemon_internal::StatOutsideRacyWindow;
using daemon_internal::WallNowNs;
namespace {

std::string CacheKeyWithSecret(const fs::path& file, const Digest& secret) {
  std::string key = file.generic_string();
  key.push_back('\0');
  key.append(reinterpret_cast<const char*>(secret.data()), secret.size());
  return key;
}

size_t EstimateStatIndexBytes(
    const std::unordered_map<std::string, StatIndexEntry>& entries) {
  size_t total = 64;
  for (const auto& [k, v] : entries) {
    total += k.size() + v.path.size() + sizeof(StatIndexEntry) + 64;
  }
  return total;
}

size_t EstimateSummaryBytes(const SummaryFile& file) {
  size_t total = 64;
  for (const auto& u : file.m_Units) {
    total += sizeof(UnitSummary) + u.m_Deps.size() * sizeof(Digest);
    for (const auto& f : u.m_Functions) {
      total +=
          sizeof(SummaryFunction) + f.m_Name.size() + f.m_Replaces.size() / 8 + 16;
    }
  }
  return total;
}

size_t EstimateReachBytes(const SummaryReachMap& map) {
  size_t total = 64;
  for (const auto& [uk, fns] : map.m_Units) {
    total += uk.size() + 64;
    for (const auto& [fk, fr] : fns) {
      total +=
          fk.size() + fr.m_LinkName.size() + sizeof(SummaryFunctionReach) + 64;
      for (const auto& c : fr.m_Callees) {
        total += c.size() + 24;
      }
      for (const auto& t : fr.m_NominalTypes) {
        total += t.size() + 24;
      }
    }
  }
  return total;
}

size_t EstimateWarmProgramBytes(const WarmProgramEntry& entry) {
  size_t total = sizeof(WarmProgramEntry) + 4096;
  if (entry.program) {
    for (const auto& u : entry.program->m_Units) {
      // Heuristic: checked AST + tables are roughly ~12x source size.
      total += u->m_Source ? (u->m_Source->m_Text.size() * 12 + 4096) : 4096;
    }
  }
  return total;
}

struct CachedModuleSource {
  FileStatMeta stat{};
  int64_t stored_at_ns = 0;
  std::string source_text;
  std::vector<uint32_t> line_starts;
  std::vector<Span> skip_spans;
  std::shared_ptr<const std::string> encoded_ast;
};

// NOLINTNEXTLINE(bugprone-exception-escape): std::unordered_map move allocates
// on MSVC
struct CachedStatIndex {
  FileStatMeta stat{};
  int64_t stored_at_ns = 0;
  std::unordered_map<std::string, StatIndexEntry> entries;
};

struct CachedSummaryFile {
  FileStatMeta stat{};
  int64_t stored_at_ns = 0;
  SummaryFile summary;
};

// NOLINTNEXTLINE(bugprone-exception-escape): SummaryReachMap move allocates on
// MSVC
struct CachedSummaryReach {
  FileStatMeta stat{};
  int64_t stored_at_ns = 0;
  SummaryReachMap reach;
};

struct CachedStdSnapshot {
  std::shared_ptr<const StdSnapshot> snapshot;
};

struct CachedPackageSnapshot {
  FileStatMeta stat{};
  int64_t stored_at_ns = 0;
  Digest content_digest{};
  std::shared_ptr<const PackageSnapshot> snapshot;
};

size_t EstimateStdSnapshotBytes(const StdSnapshot& snap) {
  size_t total = sizeof(StdSnapshot) + snap.RawView().size() + 256;
  for (const auto& u : snap.units) {
    total += sizeof(StdSnapshotUnitIndex) + u.module_name.size() +
             u.rel_path.size() + u.runtime_path.size() +
             u.dep_modules.size() * 32 + 64;
  }
  for (const auto& r : snap.export_routes) {
    total += sizeof(ModuleExportRoute) + r.m_FromModule.size() +
             r.m_SymbolName.size() + r.m_TargetModule.size() +
             r.m_TargetSymbol.size() +
             r.m_Hops.size() * (sizeof(ModuleExportHop) + 48) + 64;
  }
  if (snap.decoded_prog_tables) {
    total += snap.prog_size * 2 + 1024;
  }
  return total;
}

size_t EstimatePackageSnapshotBytes(const PackageSnapshot& snap) {
  size_t total = sizeof(PackageSnapshot) + snap.package_id.size() +
                 snap.upstream_deps.size() * (sizeof(PackageSnapshotDep) + 32);
  for (const auto* inputs : {&snap.std_inputs, &snap.facade_inputs}) {
    for (const auto& input : *inputs) {
      total += sizeof(PackageSourceInput) + input.rel_path.size();
    }
  }
  total += EstimateStdSnapshotBytes(snap.bundle);
  return total;
}

std::string StdSnapshotMemKey(const Digest& secret,
                              const Digest& expected_context_digest,
                              const Digest& content_mac, size_t byte_size) {
  std::string key;
  key.reserve(k_HashSize * 3 + sizeof(uint64_t));
  key.append(reinterpret_cast<const char*>(secret.data()), secret.size());
  key.append(reinterpret_cast<const char*>(expected_context_digest.data()),
             expected_context_digest.size());
  key.append(reinterpret_cast<const char*>(content_mac.data()),
             content_mac.size());
  const auto sz = static_cast<uint64_t>(byte_size);
  key.append(reinterpret_cast<const char*>(&sz), sizeof(sz));
  return key;
}

std::string PkgSnapshotMemKey(const fs::path& canonical_path,
                              const Digest& secret,
                              std::string_view expected_package_id,
                              const Digest& expected_context_digest) {
  const std::string path_str = canonical_path.generic_string();
  std::string key;
  key.reserve(path_str.size() + 2 + k_HashSize * 2 + expected_package_id.size());
  key.append(path_str);
  key.push_back('\0');
  key.append(reinterpret_cast<const char*>(secret.data()), secret.size());
  key.append(expected_package_id.data(), expected_package_id.size());
  key.push_back('\0');
  key.append(reinterpret_cast<const char*>(expected_context_digest.data()),
             expected_context_digest.size());
  return key;
}

struct CacheState {
  std::mutex sources_mu;
  DaemonLru<std::string, CachedModuleSource> sources{
      kModuleSourceCacheMaxEntries, kModuleSourceCacheMaxBytes};

  std::mutex stat_mu;
  DaemonLru<std::string, CachedStatIndex> stat_indices{16, size_t{64} << 20};

  std::mutex summary_mu;
  DaemonLru<std::string, CachedSummaryFile> summaries{32, size_t{64} << 20};
  DaemonLru<std::string, CachedSummaryReach> reaches{32, size_t{64} << 20};

  std::mutex program_mu;
  // Keep up to 4 recent checked programs (e.g. O0 + O2, or two active
  // projects), capped at 384 MiB.
  DaemonLru<std::string, std::unique_ptr<WarmProgramEntry>> programs{
      4, size_t{384} << 20};

  std::mutex snapshot_mu;
  // Bounded decoded snapshot caches for `std.cxmod` (16 entries / 64 MiB) and
  // `.cxpkgmod` (48 entries / 64 MiB) so warm daemon requests reuse decoded
  // tables without disk re-parse.
  DaemonLru<std::string, CachedStdSnapshot> std_snapshots{16, size_t{64} << 20};
  DaemonLru<std::string, CachedPackageSnapshot> pkg_snapshots{48,
                                                              size_t{64} << 20};

  std::mutex hooks_mu;
  std::vector<DaemonExtraEvictHook> extra_evict_hooks;
};

std::atomic<bool> g_request_hit{false};
std::atomic<uint64_t> g_ast_reuse_count{0};
std::atomic<uint64_t> g_ast_miss_count{0};
std::atomic<uint64_t> g_ast_corrupt_fallback_count{0};
std::atomic<uint64_t> g_snapshot_mem_hit_count{0};
std::atomic<uint64_t> g_snapshot_mem_miss_count{0};
std::mutex g_ast_trace_mu;

bool AstTraceEnabled() {
  if (!daemon_is_server_process()) {
    return false;
  }
  const auto v = TryAgniEnv("DAEMON_AST_TRACE");
  return v && *v == "1";
}

bool SnapshotTraceEnabled() {
  if (!daemon_is_server_process()) {
    return false;
  }
  const auto v = TryAgniEnv("DAEMON_SNAPSHOT_TRACE");
  if (v && *v == "1") {
    return true;
  }
  return AstTraceEnabled();
}

void TraceSnapshotLine(std::string_view line) {
  if (!SnapshotTraceEnabled()) {
    return;
  }
  const std::lock_guard<std::mutex> lock(g_ast_trace_mu);
  std::cerr << line << '\n';
}

std::string AstFaultMode() {
  if (!daemon_is_server_process()) {
    return {};
  }
  const auto fault = TryAgniEnv("DAEMON_AST_FAULT");
  return (fault && *fault) ? **fault : std::string{};
}

void TraceAstLine(std::string_view line) {
  if (!AstTraceEnabled()) {
    return;
  }
  const std::lock_guard<std::mutex> lock(g_ast_trace_mu);
  std::cerr << line << '\n';
}

CacheState& State() {
  static CacheState instance;
  return instance;
}

}  // namespace

// --- 1. Module Source & Parsed-AST Cache ---

namespace {
bool StatCacheTrustworthy(const FileStatMeta& st, int64_t now_ns) {
  return (st.m_FileIdLo != 0 || st.m_FileIdHi != 0) &&
         StatOutsideRacyWindow(st, now_ns);
}

void StoreModuleSourceImpl(const fs::path& canonical_path,
                           const FileStatMeta& stat, const Source& source,
                           std::vector<Span> skip_spans,
                           std::shared_ptr<const std::string> encoded_ast,
                           uint64_t node_count) {
  if (!daemon_is_server_process() || !source.m_Diagnostics.empty() ||
      !source.m_Warnings.empty()) {
    return;
  }
  // Verify the file was not modified concurrently between pre-read stat and
  // store.
  const auto st_after = QueryFileStat(canonical_path);
  if (!st_after || *st_after != stat || stat.m_Size != source.m_Text.size()) {
    return;
  }
  const int64_t stored_ns = WallNowNs();
  const size_t ast_bytes = encoded_ast ? encoded_ast->size() : 0;
  const size_t skip_bytes = skip_spans.size() * sizeof(Span);
  CachedModuleSource entry;
  entry.stat = stat;
  entry.stored_at_ns = stored_ns;
  entry.source_text = source.m_Text;
  entry.line_starts = source.m_LineStarts;
  entry.skip_spans = std::move(skip_spans);
  entry.encoded_ast = std::move(encoded_ast);
  const size_t bytes = entry.source_text.size() +
                       entry.line_starts.size() * sizeof(uint32_t) +
                       skip_bytes + ast_bytes + 128;
  const bool has_ast = (ast_bytes > 0);
  {
    const std::lock_guard<std::mutex> lock(State().sources_mu);
    State().sources.Put(canonical_path.generic_string(), std::move(entry),
                        bytes);
  }
  if (has_ast) {
    TraceAstLine("daemon-ast store path=" + canonical_path.generic_string() +
                 " bytes=" + std::to_string(ast_bytes) +
                 " nodes=" + std::to_string(node_count));
  }
}
}  // namespace

bool DaemonLookupModuleAst(const fs::path& canonical_path, size_t source_limit,
                           ModuleAstLookup& out) {
  out = ModuleAstLookup{};
  if (!daemon_is_server_process()) {
    return false;
  }
  const auto cur_stat = QueryFileStat(canonical_path);
  if (!cur_stat) {
    return false;
  }
  out.m_Stat = *cur_stat;
  // Always enforce `source_limit` even on cache hit (a lowered limit must still
  // trigger TooLarge).
  if (cur_stat->m_Size > source_limit) {
    return false;
  }
  const std::string key = canonical_path.generic_string();

  CachedModuleSource snapshot;
  bool found = false;
  bool stat_exact = false;
  std::string miss_reason = "not_cached";
  {
    const std::lock_guard<std::mutex> lock(State().sources_mu);
    if (auto* entry = State().sources.Get(key)) {
      if (entry->stat == *cur_stat) {
        snapshot = *entry;
        found = true;
        stat_exact = true;
      } else if (entry->stat.m_Size == cur_stat->m_Size) {
        // Same size with updated mtime/ctime (e.g., rewritten identical file):
        // verify bytes once below so unchanged files still reuse the cached
        // line index and AST.
        snapshot = *entry;
        found = true;
        stat_exact = false;
      } else {
        // Size changed cleanly: evict stale entry so an old AST cannot linger.
        State().sources.Erase(key);
        miss_reason = "size_changed";
      }
    }
  }
  if (!found) {
    const uint64_t misses =
        g_ast_miss_count.fetch_add(1, std::memory_order_relaxed) + 1;
    TraceAstLine("daemon-ast miss path=" + key + " reason=" + miss_reason +
                 " misses=" + std::to_string(misses));
    return false;
  }

  const int64_t now_ns = WallNowNs();
  if (stat_exact && StatOutsideRacyWindow(*cur_stat, snapshot.stored_at_ns) &&
      StatOutsideRacyWindow(*cur_stat, now_ns)) {
    out.m_SourceHit = true;
    out.m_SourceText = std::move(snapshot.source_text);
    out.m_LineStarts = std::move(snapshot.line_starts);
    out.m_SkipSpans = std::move(snapshot.skip_spans);
    out.m_AstBytes = std::move(snapshot.encoded_ast);
    out.m_AstHit = (out.m_AstBytes != nullptr);
    DaemonNoteCacheHit();
    return true;
  }

  // Inside the 2-second racily-clean window (at store time or lookup time) or
  // mtime-touched with same size: read once from OS page cache and compare
  // bytes.
  auto read = ReadBounded(canonical_path, source_limit);
  const auto st_after_read = QueryFileStat(canonical_path);
  if (read.m_Status != BoundedRead::Status::Ok) {
    return false;
  }
  if (read.m_Text == snapshot.source_text) {
    if (st_after_read && *st_after_read == *cur_stat) {
      const std::lock_guard<std::mutex> lock(State().sources_mu);
      if (auto* entry = State().sources.Get(key)) {
        if (entry->source_text == read.m_Text) {
          entry->stat = *cur_stat;
          entry->stored_at_ns = now_ns;
        }
      }
    }
    out.m_SourceHit = true;
    out.m_SourceText = std::move(read.m_Text);
    out.m_LineStarts = std::move(snapshot.line_starts);
    out.m_SkipSpans = std::move(snapshot.skip_spans);
    out.m_AstBytes = std::move(snapshot.encoded_ast);
    out.m_AstHit = (out.m_AstBytes != nullptr);
    DaemonNoteCacheHit();
    return true;
  }
  // File changed within the same mtime/size tick: invalidate stale cache entry
  // and return fresh bytes so caller avoids re-reading disk.
  {
    const std::lock_guard<std::mutex> lock(State().sources_mu);
    if (auto* entry = State().sources.Get(key)) {
      if (entry->source_text == snapshot.source_text) {
        State().sources.Erase(key);
      }
    }
  }
  const uint64_t misses =
      g_ast_miss_count.fetch_add(1, std::memory_order_relaxed) + 1;
  TraceAstLine("daemon-ast miss path=" + key +
               " reason=content_changed misses=" + std::to_string(misses));
  out.m_SourceText = std::move(read.m_Text);
  return false;
}

bool DaemonLookupModuleSource(const fs::path& canonical_path,
                              size_t source_limit, ModuleSourceLookup& out) {
  out = ModuleSourceLookup{};
  ModuleAstLookup full;
  const bool hit = DaemonLookupModuleAst(canonical_path, source_limit, full);
  out.stat = full.m_Stat;
  out.source_text = std::move(full.m_SourceText);
  out.line_starts = std::move(full.m_LineStarts);
  return hit;
}

bool DaemonDecodeModuleAst(const fs::path& canonical_path,
                           const std::string& bytes, size_t source_size,
                           Module& out) {
  const std::string fault = AstFaultMode();
  bool decoded_ok = false;
  if (fault == "truncate") {
    const size_t cut = bytes.size() / 2;
    decoded_ok = DecodeModuleAst(std::string_view(bytes).substr(0, cut),
                                 source_size, out);
  } else if (fault == "corrupt") {
    std::string broken = bytes;
    if (broken.size() > kAstCodecHeaderBytes) {
      broken[kAstCodecHeaderBytes +
             (broken.size() - kAstCodecHeaderBytes) / 2] ^= 0x5Au;
    } else if (!broken.empty()) {
      broken[0] ^= 0x5Au;
    }
    decoded_ok = DecodeModuleAst(broken, source_size, out);
  } else {
    decoded_ok = DecodeModuleAst(bytes, source_size, out);
  }
  if (!decoded_ok) {
    const uint64_t fallbacks =
        g_ast_corrupt_fallback_count.fetch_add(1, std::memory_order_relaxed) +
        1;
    TraceAstLine(
        "daemon-ast corrupt-fallback path=" + canonical_path.generic_string() +
        " fallbacks=" + std::to_string(fallbacks));
    return false;
  }
  const uint64_t reuses =
      g_ast_reuse_count.fetch_add(1, std::memory_order_relaxed) + 1;
  DaemonNoteCacheHit();
  TraceAstLine("daemon-ast hit path=" + canonical_path.generic_string() +
               " reuse_count=" + std::to_string(reuses));
  return true;
}

void DaemonStoreModuleSource(const fs::path& canonical_path,
                             const FileStatMeta& stat, const Source& source) {
  StoreModuleSourceImpl(canonical_path, stat, source, {}, nullptr, 0);
}

void DaemonStoreModuleAst(const fs::path& canonical_path,
                          const FileStatMeta& stat, const Source& source,
                          const std::vector<Span>& skip_spans,
                          const Module& module) {
  if (!daemon_is_server_process() || !source.m_Diagnostics.empty() ||
      !source.m_Warnings.empty()) {
    return;
  }
  auto encoded = EncodeModuleAst(module);
  std::shared_ptr<const std::string> blob;
  uint64_t node_count = 0;
  if (encoded) {
    node_count = encoded->node_count;
    blob = std::make_shared<const std::string>(std::move(encoded->bytes));
  }
  StoreModuleSourceImpl(canonical_path, stat, source, skip_spans,
                        std::move(blob), node_count);
}

uint64_t DaemonAstReuseCount() noexcept {
  return g_ast_reuse_count.load(std::memory_order_relaxed);
}

uint64_t DaemonAstMissCount() noexcept {
  return g_ast_miss_count.load(std::memory_order_relaxed);
}

uint64_t DaemonAstCorruptFallbackCount() noexcept {
  return g_ast_corrupt_fallback_count.load(std::memory_order_relaxed);
}

void DaemonResetAstReuseCount() noexcept {
  g_ast_reuse_count.store(0, std::memory_order_relaxed);
  g_ast_miss_count.store(0, std::memory_order_relaxed);
  g_ast_corrupt_fallback_count.store(0, std::memory_order_relaxed);
}

void DaemonNoteAstSkipMismatch(const std::filesystem::path& canonical_path) {
  const uint64_t misses =
      g_ast_miss_count.fetch_add(1, std::memory_order_relaxed) + 1;
  TraceAstLine("daemon-ast miss path=" + canonical_path.generic_string() +
               " reason=skip_mismatch misses=" + std::to_string(misses));
}

bool DaemonAstFaultInjectionActive() noexcept {
  return !AstFaultMode().empty();
}

// --- 2. Warm StatIndex Cache ---

bool DaemonLookupStatIndex(
    const fs::path& file, const Digest& secret,
    std::unordered_map<std::string, StatIndexEntry>& out) {
  if (!daemon_is_server_process()) {
    return false;
  }
  const int64_t now_ns = WallNowNs();
  const auto cur_stat = QueryFileStat(file);
  if (!cur_stat || !StatCacheTrustworthy(*cur_stat, now_ns)) {
    return false;
  }
  const std::string key = CacheKeyWithSecret(file, secret);
  const std::lock_guard<std::mutex> lock(State().stat_mu);
  if (auto* entry = State().stat_indices.Get(key)) {
    if (entry->stat == *cur_stat &&
        StatCacheTrustworthy(*cur_stat, entry->stored_at_ns)) {
      out = entry->entries;
      DaemonNoteCacheHit();
      return true;
    }
  }
  return false;
}

void DaemonStoreStatIndex(
    const fs::path& file, const Digest& secret,
    const std::unordered_map<std::string, StatIndexEntry>& entries) {
  if (!daemon_is_server_process()) {
    return;
  }
  const auto cur_stat = QueryFileStat(file);
  if (!cur_stat) {
    return;
  }
  CachedStatIndex item{*cur_stat, WallNowNs(), entries};
  const size_t bytes = EstimateStatIndexBytes(item.entries);
  const std::string key = CacheKeyWithSecret(file, secret);
  const std::lock_guard<std::mutex> lock(State().stat_mu);
  State().stat_indices.Put(key, std::move(item), bytes);
}

// --- 3. Warm Summary & Reach Cache ---

std::optional<SummaryFile> DaemonLookupSummaryFile(const fs::path& file,
                                                   const Digest& secret) {
  if (!daemon_is_server_process()) {
    return std::nullopt;
  }
  const int64_t now_ns = WallNowNs();
  const auto cur_stat = QueryFileStat(file);
  if (!cur_stat || !StatCacheTrustworthy(*cur_stat, now_ns)) {
    return std::nullopt;
  }
  const std::string key = CacheKeyWithSecret(file, secret);
  const std::lock_guard<std::mutex> lock(State().summary_mu);
  if (auto* entry = State().summaries.Get(key)) {
    if (entry->stat == *cur_stat &&
        StatCacheTrustworthy(*cur_stat, entry->stored_at_ns)) {
      DaemonNoteCacheHit();
      return entry->summary;
    }
  }
  return std::nullopt;
}

void DaemonStoreSummaryFile(const fs::path& file, const Digest& secret,
                            const SummaryFile& summary) {
  if (!daemon_is_server_process()) {
    return;
  }
  const auto cur_stat = QueryFileStat(file);
  if (!cur_stat) {
    return;
  }
  CachedSummaryFile item{*cur_stat, WallNowNs(), summary};
  const size_t bytes = EstimateSummaryBytes(item.summary);
  const std::string key = CacheKeyWithSecret(file, secret);
  const std::lock_guard<std::mutex> lock(State().summary_mu);
  State().summaries.Put(key, std::move(item), bytes);
}

std::optional<SummaryReachMap> DaemonLookupSummaryReach(const fs::path& file,
                                                        const Digest& secret) {
  if (!daemon_is_server_process()) {
    return std::nullopt;
  }
  const int64_t now_ns = WallNowNs();
  const auto cur_stat = QueryFileStat(file);
  if (!cur_stat || !StatCacheTrustworthy(*cur_stat, now_ns)) {
    return std::nullopt;
  }
  const std::string key = CacheKeyWithSecret(file, secret);
  const std::lock_guard<std::mutex> lock(State().summary_mu);
  if (auto* entry = State().reaches.Get(key)) {
    if (entry->stat == *cur_stat &&
        StatCacheTrustworthy(*cur_stat, entry->stored_at_ns)) {
      DaemonNoteCacheHit();
      return entry->reach;
    }
  }
  return std::nullopt;
}

void DaemonStoreSummaryReach(const fs::path& file, const Digest& secret,
                             const SummaryReachMap& reach) {
  if (!daemon_is_server_process()) {
    return;
  }
  const auto cur_stat = QueryFileStat(file);
  if (!cur_stat) {
    return;
  }
  CachedSummaryReach item{*cur_stat, WallNowNs(), reach};
  const size_t bytes = EstimateReachBytes(item.reach);
  const std::string key = CacheKeyWithSecret(file, secret);
  const std::lock_guard<std::mutex> lock(State().summary_mu);
  State().reaches.Put(key, std::move(item), bytes);
}

// --- 4. Warm Checked Program Cache ---

std::unique_ptr<WarmProgramEntry> DaemonTakeWarmProgram(
    const std::string& context_key) {
  if (!daemon_is_server_process()) {
    return nullptr;
  }
  const std::lock_guard<std::mutex> lock(State().program_mu);
  if (auto taken = State().programs.Take(context_key)) {
    return std::move(*taken);
  }
  return nullptr;
}

void DaemonStoreWarmProgram(std::unique_ptr<WarmProgramEntry> entry) {
  if (!daemon_is_server_process() || !entry || !entry->program ||
      entry->context_key.empty()) {
    return;
  }
  const size_t bytes = EstimateWarmProgramBytes(*entry);
  const std::string key = entry->context_key;
  const std::lock_guard<std::mutex> lock(State().program_mu);
  State().programs.Put(key, std::move(entry), bytes);
}

// --- 5. In-memory Decoded Snapshot Cache (`std.cxmod` & `.cxpkgmod`) ---

std::optional<StdSnapshot> DaemonLookupStdSnapshot(
    const Digest& secret, const Digest& expected_context_digest,
    const Digest& content_mac, size_t byte_size) {
  if (!daemon_is_server_process()) {
    return std::nullopt;
  }
  const std::string key = StdSnapshotMemKey(secret, expected_context_digest,
                                            content_mac, byte_size);
  std::shared_ptr<const StdSnapshot> hit_snap;
  {
    const std::lock_guard<std::mutex> lock(State().snapshot_mu);
    if (auto* entry = State().std_snapshots.Get(key)) {
      hit_snap = entry->snapshot;
    }
  }
  if (hit_snap) {
    const uint64_t hits =
        g_snapshot_mem_hit_count.fetch_add(1, std::memory_order_relaxed) + 1;
    DaemonNoteCacheHit();
    TraceSnapshotLine(
        "daemon-snapshot hit kind=std bytes=" + std::to_string(byte_size) +
        " daemon_snapshot_mem_hit=" + std::to_string(hits));
    return *hit_snap;
  }
  const uint64_t misses =
      g_snapshot_mem_miss_count.fetch_add(1, std::memory_order_relaxed) + 1;
  TraceSnapshotLine("daemon-snapshot miss kind=std reason=not_cached misses=" +
                    std::to_string(misses));
  return std::nullopt;
}

void DaemonStoreStdSnapshot(const Digest& secret,
                            const Digest& expected_context_digest,
                            const Digest& content_mac, size_t byte_size,
                            const StdSnapshot& snapshot) {
  if (!daemon_is_server_process()) {
    return;
  }
  const std::string key = StdSnapshotMemKey(secret, expected_context_digest,
                                            content_mac, byte_size);
  const size_t est_bytes = EstimateStdSnapshotBytes(snapshot);
  CachedStdSnapshot item;
  item.snapshot = std::make_shared<const StdSnapshot>(snapshot);
  {
    const std::lock_guard<std::mutex> lock(State().snapshot_mu);
    State().std_snapshots.Put(key, std::move(item), est_bytes);
  }
  TraceSnapshotLine("daemon-snapshot store kind=std bytes=" +
                    std::to_string(est_bytes));
}

bool DaemonLookupPackageSnapshot(const fs::path& file, const Digest& secret,
                                 std::string_view expected_package_id,
                                 const Digest& expected_context_digest,
                                 size_t max_bytes, PackageSnapshotLookup& out) {
  out = PackageSnapshotLookup{};
  if (!daemon_is_server_process()) {
    return false;
  }
  std::error_code ec;
  const fs::path canon = fs::weakly_canonical(file, ec);
  const fs::path& key_path = ec ? file : canon;
  const auto cur_stat = QueryFileStat(key_path);
  if (!cur_stat) {
    return false;
  }
  out.stat = *cur_stat;
  if (cur_stat->m_Size > max_bytes) {
    return false;
  }
  const std::string key = PkgSnapshotMemKey(
      key_path, secret, expected_package_id, expected_context_digest);

  CachedPackageSnapshot cached;
  bool found = false;
  bool stat_exact = false;
  std::string miss_reason = "not_cached";
  {
    const std::lock_guard<std::mutex> lock(State().snapshot_mu);
    if (auto* entry = State().pkg_snapshots.Get(key)) {
      if (entry->stat == *cur_stat) {
        cached = *entry;
        found = true;
        stat_exact = true;
      } else if (entry->stat.m_Size == cur_stat->m_Size) {
        cached = *entry;
        found = true;
        stat_exact = false;
      } else {
        State().pkg_snapshots.Erase(key);
        miss_reason = "size_changed";
      }
    }
  }
  if (!found || !cached.snapshot) {
    const uint64_t misses =
        g_snapshot_mem_miss_count.fetch_add(1, std::memory_order_relaxed) + 1;
    TraceSnapshotLine(
        "daemon-snapshot miss kind=pkg path=" + key_path.generic_string() +
        " reason=" + miss_reason + " misses=" + std::to_string(misses));
    return false;
  }

  const int64_t now_ns = WallNowNs();
  if (stat_exact && StatOutsideRacyWindow(*cur_stat, cached.stored_at_ns) &&
      StatOutsideRacyWindow(*cur_stat, now_ns)) {
    const uint64_t hits =
        g_snapshot_mem_hit_count.fetch_add(1, std::memory_order_relaxed) + 1;
    DaemonNoteCacheHit();
    TraceSnapshotLine(
        "daemon-snapshot hit kind=pkg path=" + key_path.generic_string() +
        " fast_stat=1 daemon_snapshot_mem_hit=" + std::to_string(hits));
    out.hit = true;
    out.snapshot = *cached.snapshot;
    return true;
  }

  // Inside the 2-second racily-clean window or mtime/ctime touched with same
  // size: read once and verify exact BLAKE3 content digest before trusting
  // cache.
  auto raw = ReadRegularCacheFile(key_path, "package snapshot file", max_bytes);
  const auto post_stat = QueryFileStat(key_path);
  if (!raw) {
    const std::lock_guard<std::mutex> lock(State().snapshot_mu);
    State().pkg_snapshots.Erase(key);
    return false;
  }
  const Digest disk_digest = HashBytes(*raw);
  if (DigestEqual(disk_digest, cached.content_digest)) {
    if (post_stat && *post_stat == *cur_stat) {
      const std::lock_guard<std::mutex> lock(State().snapshot_mu);
      if (auto* entry = State().pkg_snapshots.Get(key)) {
        if (DigestEqual(entry->content_digest, disk_digest)) {
          entry->stat = *cur_stat;
          entry->stored_at_ns = now_ns;
        }
      }
    }
    const uint64_t hits =
        g_snapshot_mem_hit_count.fetch_add(1, std::memory_order_relaxed) + 1;
    DaemonNoteCacheHit();
    TraceSnapshotLine(
        "daemon-snapshot hit kind=pkg path=" + key_path.generic_string() +
        " fast_stat=0 daemon_snapshot_mem_hit=" + std::to_string(hits));
    out.hit = true;
    out.snapshot = *cached.snapshot;
    return true;
  }

  // File bytes changed: invalidate stale entry immediately and pass fresh bytes
  // to caller.
  {
    const std::lock_guard<std::mutex> lock(State().snapshot_mu);
    if (auto* entry = State().pkg_snapshots.Get(key)) {
      if (DigestEqual(entry->content_digest, cached.content_digest)) {
        State().pkg_snapshots.Erase(key);
      }
    }
  }
  const uint64_t misses =
      g_snapshot_mem_miss_count.fetch_add(1, std::memory_order_relaxed) + 1;
  TraceSnapshotLine(
      "daemon-snapshot miss kind=pkg path=" + key_path.generic_string() +
      " reason=content_changed misses=" + std::to_string(misses));
  out.stat = (post_stat && *post_stat == *cur_stat) ? post_stat : std::nullopt;
  out.fresh_bytes = std::move(*raw);
  out.fresh_digest = disk_digest;
  return false;
}

void DaemonStorePackageSnapshot(const fs::path& file, const Digest& secret,
                                std::string_view expected_package_id,
                                const Digest& expected_context_digest,
                                const FileStatMeta& stat,
                                const Digest& content_digest,
                                const PackageSnapshot& snapshot) {
  if (!daemon_is_server_process()) {
    return;
  }
  std::error_code ec;
  const fs::path canon = fs::weakly_canonical(file, ec);
  const fs::path& key_path = ec ? file : canon;
  const auto st_after = QueryFileStat(key_path);
  if (!st_after || *st_after != stat) {
    return;
  }
  const std::string key = PkgSnapshotMemKey(
      key_path, secret, expected_package_id, expected_context_digest);
  const size_t est_bytes = EstimatePackageSnapshotBytes(snapshot);
  CachedPackageSnapshot item;
  item.stat = stat;
  item.stored_at_ns = WallNowNs();
  item.content_digest = content_digest;
  item.snapshot = std::make_shared<const PackageSnapshot>(snapshot);
  {
    const std::lock_guard<std::mutex> lock(State().snapshot_mu);
    State().pkg_snapshots.Put(key, std::move(item), est_bytes);
  }
  TraceSnapshotLine(
      "daemon-snapshot store kind=pkg path=" + key_path.generic_string() +
      " bytes=" + std::to_string(est_bytes));
}

uint64_t DaemonSnapshotMemHitCount() noexcept {
  return g_snapshot_mem_hit_count.load(std::memory_order_relaxed);
}

uint64_t DaemonSnapshotMemMissCount() noexcept {
  return g_snapshot_mem_miss_count.load(std::memory_order_relaxed);
}

void DaemonResetSnapshotMemCounts() noexcept {
  g_snapshot_mem_hit_count.store(0, std::memory_order_relaxed);
  g_snapshot_mem_miss_count.store(0, std::memory_order_relaxed);
}

// --- Management & stats ---

void DaemonNoteCacheHit() noexcept {
  g_request_hit.store(true, std::memory_order_relaxed);
}

bool DaemonConsumeCacheHit() noexcept {
  return g_request_hit.exchange(false, std::memory_order_acq_rel);
}

uint64_t DaemonCacheTotalEntries() {
  uint64_t total = 0;
  {
    const std::lock_guard<std::mutex> lock(State().sources_mu);
    total += State().sources.size();
  }
  {
    const std::lock_guard<std::mutex> lock(State().stat_mu);
    total += State().stat_indices.size();
  }
  {
    const std::lock_guard<std::mutex> lock(State().summary_mu);
    total += State().summaries.size() + State().reaches.size();
  }
  {
    const std::lock_guard<std::mutex> lock(State().program_mu);
    total += State().programs.size();
  }
  {
    const std::lock_guard<std::mutex> lock(State().snapshot_mu);
    total += State().std_snapshots.size() + State().pkg_snapshots.size();
  }
  return total;
}

void DaemonRegisterExtraEvictHook(DaemonExtraEvictHook hook) {
  if (!hook) {
    return;
  }
  const std::lock_guard<std::mutex> lock(State().hooks_mu);
  State().extra_evict_hooks.push_back(hook);
}

void DaemonCacheEvictAll() {
  {
    const std::lock_guard<std::mutex> lock(State().sources_mu);
    State().sources.clear();
  }
  {
    const std::lock_guard<std::mutex> lock(State().stat_mu);
    State().stat_indices.clear();
  }
  {
    const std::lock_guard<std::mutex> lock(State().summary_mu);
    State().summaries.clear();
    State().reaches.clear();
  }
  {
    const std::lock_guard<std::mutex> lock(State().program_mu);
    State().programs.clear();
  }
  {
    const std::lock_guard<std::mutex> lock(State().snapshot_mu);
    State().std_snapshots.clear();
    State().pkg_snapshots.clear();
  }
  std::vector<DaemonExtraEvictHook> hooks;
  {
    const std::lock_guard<std::mutex> lock(State().hooks_mu);
    hooks = State().extra_evict_hooks;
  }
  for (const auto hook : hooks) {
    hook();
  }
}

}  // namespace Agni
