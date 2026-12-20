#include "daemon/daemon_cache.h"
#include "daemon/lru.h"
#include "daemon/metadata_cache.h"
#include "daemon/module_cache.h"
#include "daemon/snapshot_cache.h"
#include "daemon/warm_program.h"

#include "cache/snapshot/syntax_codec.h"
#include "base/concurrency/worker_pool.h"
#include "daemon.hpp"
#include "platform/environment.h"
#include "platform/files.h"
#include "source/filesystem_probe.h"
#include "base/digest.h"
#include "platform/file_stat.h"
#include "cache/files.h"
#include "cache/stat_index.h"
#include "cache/surface_dependencies.h"
#include "hash.hpp"
#include "cache/summary_records.h"
#include "source/source_limits.h"

#include <atomic>
#include <chrono>
#include <iostream>
#include <mutex>

namespace crux {
namespace fs = std::filesystem;

namespace {

int64_t wall_now_ns() {
    const auto now = std::chrono::system_clock::now().time_since_epoch();
    return std::chrono::duration_cast<std::chrono::nanoseconds>(now).count();
}

bool stat_outside_racy_window(const FileStatMeta& st, int64_t ref_ns) {
    if (st.file_id_lo == 0 && st.file_id_hi == 0) {
        return false;
    }
    if (st.mtime_ns <= 0 || st.mtime_ns > ref_ns ||
        (ref_ns - st.mtime_ns) <= stat_index_racily_clean_ns) {
        return false;
    }
    if (st.ctime_ns > 0 &&
        (st.ctime_ns > ref_ns || (ref_ns - st.ctime_ns) <= stat_index_racily_clean_ns)) {
        return false;
    }
    return true;
}

std::string cache_key_with_secret(const fs::path& file, const Digest& secret) {
    std::string key = file.generic_string();
    key.push_back('\0');
    key.append(reinterpret_cast<const char*>(secret.data()), secret.size());
    return key;
}

size_t estimate_stat_index_bytes(const std::unordered_map<std::string, StatIndexEntry>& entries) {
    size_t total = 64;
    for (const auto& [k, v] : entries) {
        total += k.size() + v.path.size() + sizeof(StatIndexEntry) + 64;
    }
    return total;
}

size_t estimate_summary_bytes(const SummaryFile& file) {
    size_t total = 64;
    for (const auto& u : file.units) {
        total += sizeof(UnitSummary) + u.deps.size() * sizeof(Digest);
        for (const auto& f : u.functions) {
            total += sizeof(SummaryFunction) + f.name.size() + f.replaces.size() / 8 + 16;
        }
    }
    return total;
}

size_t estimate_reach_bytes(const SummaryReachMap& map) {
    size_t total = 64;
    for (const auto& [uk, fns] : map.units) {
        total += uk.size() + 64;
        for (const auto& [fk, fr] : fns) {
            total += fk.size() + fr.link_name.size() + sizeof(SummaryFunctionReach) + 64;
            for (const auto& c : fr.callees) {
                total += c.size() + 24;
            }
            for (const auto& t : fr.nominal_types) {
                total += t.size() + 24;
            }
        }
    }
    return total;
}

size_t estimate_warm_program_bytes(const WarmProgramEntry& entry) {
    size_t total = sizeof(WarmProgramEntry) + 4096;
    if (entry.program) {
        for (const auto& u : entry.program->units) {
            // Heuristic: checked AST + tables are roughly ~12x source size.
            total += u->source ? (u->source->text.size() * 12 + 4096) : 4096;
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

// NOLINTNEXTLINE(bugprone-exception-escape): std::unordered_map move allocates on MSVC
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

// NOLINTNEXTLINE(bugprone-exception-escape): SummaryReachMap move allocates on MSVC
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

size_t estimate_std_snapshot_bytes(const StdSnapshot& snap) {
    size_t total = sizeof(StdSnapshot) + snap.raw_view().size() + 256;
    for (const auto& u : snap.units) {
        total += sizeof(StdSnapshotUnitIndex) + u.module_name.size() + u.rel_path.size() +
                 u.runtime_path.size() + u.dep_modules.size() * 32 + 64;
    }
    for (const auto& r : snap.export_routes) {
        total += sizeof(StdSnapshotExportRoute) + r.from_module.size() + r.symbol_name.size() +
                 r.target_module.size() + r.target_symbol.size() +
                 r.hops.size() * (sizeof(StdSnapshotExportHop) + 48) + 64;
    }
    if (snap.decoded_prog_tables) {
        total += snap.prog_size * 2 + 1024;
    }
    return total;
}

size_t estimate_package_snapshot_bytes(const PackageSnapshot& snap) {
    size_t total = sizeof(PackageSnapshot) + snap.package_id.size() +
                   snap.upstream_deps.size() * (sizeof(PackageSnapshotDep) + 32);
    for (const auto* inputs : {&snap.std_inputs, &snap.facade_inputs}) {
        for (const auto& input : *inputs) {
            total += sizeof(PackageSourceInput) + input.rel_path.size();
        }
    }
    total += estimate_std_snapshot_bytes(snap.bundle);
    return total;
}

std::string std_snapshot_mem_key(const Digest& secret, const Digest& expected_context_digest,
                                 const Digest& content_mac, size_t byte_size) {
    std::string key;
    key.reserve(hash_size * 3 + sizeof(uint64_t));
    key.append(reinterpret_cast<const char*>(secret.data()), secret.size());
    key.append(reinterpret_cast<const char*>(expected_context_digest.data()),
               expected_context_digest.size());
    key.append(reinterpret_cast<const char*>(content_mac.data()), content_mac.size());
    const auto sz = static_cast<uint64_t>(byte_size);
    key.append(reinterpret_cast<const char*>(&sz), sizeof(sz));
    return key;
}

std::string pkg_snapshot_mem_key(const fs::path& canonical_path, const Digest& secret,
                                 std::string_view expected_package_id,
                                 const Digest& expected_context_digest) {
    const std::string path_str = canonical_path.generic_string();
    std::string key;
    key.reserve(path_str.size() + 2 + hash_size * 2 + expected_package_id.size());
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
    DaemonLru<std::string, CachedModuleSource> sources{module_source_cache_max_entries,
                                                       module_source_cache_max_bytes};

    std::mutex stat_mu;
    DaemonLru<std::string, CachedStatIndex> stat_indices{16, size_t{64} << 20};

    std::mutex summary_mu;
    DaemonLru<std::string, CachedSummaryFile> summaries{32, size_t{64} << 20};
    DaemonLru<std::string, CachedSummaryReach> reaches{32, size_t{64} << 20};

    std::mutex program_mu;
    // Keep up to 4 recent checked programs (e.g. O0 + O2, or two active projects), capped at 384
    // MiB.
    DaemonLru<std::string, std::unique_ptr<WarmProgramEntry>> programs{4, size_t{384} << 20};

    std::mutex snapshot_mu;
    // Bounded decoded snapshot caches for `std.cxmod` (16 entries / 64 MiB) and `.cxpkgmod`
    // (48 entries / 64 MiB) so warm daemon requests reuse decoded tables without disk re-parse.
    DaemonLru<std::string, CachedStdSnapshot> std_snapshots{16, size_t{64} << 20};
    DaemonLru<std::string, CachedPackageSnapshot> pkg_snapshots{48, size_t{64} << 20};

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

bool ast_trace_enabled() {
    if (!daemon_is_server_process()) {
        return false;
    }
    const auto v = AgniEnv("DAEMON_AST_TRACE");
    return v && *v == "1";
}

bool snapshot_trace_enabled() {
    if (!daemon_is_server_process()) {
        return false;
    }
    const auto v = AgniEnv("DAEMON_SNAPSHOT_TRACE");
    if (v && *v == "1") {
        return true;
    }
    return ast_trace_enabled();
}

void trace_snapshot_line(std::string_view line) {
    if (!snapshot_trace_enabled()) {
        return;
    }
    const std::lock_guard<std::mutex> lock(g_ast_trace_mu);
    std::cerr << line << '\n';
}

std::string ast_fault_mode() {
    if (!daemon_is_server_process()) {
        return {};
    }
    return AgniEnv("DAEMON_AST_FAULT").value_or("");
}

void trace_ast_line(std::string_view line) {
    if (!ast_trace_enabled()) {
        return;
    }
    const std::lock_guard<std::mutex> lock(g_ast_trace_mu);
    std::cerr << line << '\n';
}

CacheState& state() {
    static CacheState instance;
    return instance;
}

} // namespace

// --- 1. Module Source & Parsed-AST Cache ---

namespace {
bool stat_cache_trustworthy(const FileStatMeta& st, int64_t now_ns) {
    return (st.file_id_lo != 0 || st.file_id_hi != 0) && stat_outside_racy_window(st, now_ns);
}

void store_module_source_impl(const fs::path& canonical_path, const FileStatMeta& stat,
                              const Source& source, std::vector<Span> skip_spans,
                              std::shared_ptr<const std::string> encoded_ast, uint64_t node_count) {
    if (!daemon_is_server_process() || !source.diagnostics.empty() || !source.warnings.empty()) {
        return;
    }
    // Verify the file was not modified concurrently between pre-read stat and store.
    const auto st_after = QueryFileStat(canonical_path);
    if (!st_after || *st_after != stat || stat.size != source.text.size()) {
        return;
    }
    const int64_t stored_ns = wall_now_ns();
    const size_t ast_bytes = encoded_ast ? encoded_ast->size() : 0;
    const size_t skip_bytes = skip_spans.size() * sizeof(Span);
    CachedModuleSource entry;
    entry.stat = stat;
    entry.stored_at_ns = stored_ns;
    entry.source_text = source.text;
    entry.line_starts = source.line_starts;
    entry.skip_spans = std::move(skip_spans);
    entry.encoded_ast = std::move(encoded_ast);
    const size_t bytes = entry.source_text.size() + entry.line_starts.size() * sizeof(uint32_t) +
                         skip_bytes + ast_bytes + 128;
    const bool has_ast = (ast_bytes > 0);
    {
        const std::lock_guard<std::mutex> lock(state().sources_mu);
        state().sources.put(canonical_path.generic_string(), std::move(entry), bytes);
    }
    if (has_ast) {
        trace_ast_line("daemon-ast store path=" + canonical_path.generic_string() + " bytes=" +
                       std::to_string(ast_bytes) + " nodes=" + std::to_string(node_count));
    }
}
} // namespace

bool daemon_lookup_module_ast(const fs::path& canonical_path, size_t source_limit,
                              ModuleAstLookup& out) {
    out = ModuleAstLookup{};
    if (!daemon_is_server_process()) {
        return false;
    }
    const auto cur_stat = QueryFileStat(canonical_path);
    if (!cur_stat) {
        return false;
    }
    out.stat = *cur_stat;
    // Always enforce `source_limit` even on cache hit (a lowered limit must still trigger
    // TooLarge).
    if (cur_stat->size > source_limit) {
        return false;
    }
    const std::string key = canonical_path.generic_string();

    CachedModuleSource snapshot;
    bool found = false;
    bool stat_exact = false;
    std::string miss_reason = "not_cached";
    {
        const std::lock_guard<std::mutex> lock(state().sources_mu);
        if (auto* entry = state().sources.get(key)) {
            if (entry->stat == *cur_stat) {
                snapshot = *entry;
                found = true;
                stat_exact = true;
            } else if (entry->stat.size == cur_stat->size) {
                // Same size with updated mtime/ctime (e.g., rewritten identical file): verify bytes
                // once below so unchanged files still reuse the cached line index and AST.
                snapshot = *entry;
                found = true;
                stat_exact = false;
            } else {
                // Size changed cleanly: evict stale entry so an old AST cannot linger.
                state().sources.erase(key);
                miss_reason = "size_changed";
            }
        }
    }
    if (!found) {
        const uint64_t misses = g_ast_miss_count.fetch_add(1, std::memory_order_relaxed) + 1;
        trace_ast_line("daemon-ast miss path=" + key + " reason=" + miss_reason +
                       " misses=" + std::to_string(misses));
        return false;
    }

    const int64_t now_ns = wall_now_ns();
    if (stat_exact && stat_outside_racy_window(*cur_stat, snapshot.stored_at_ns) &&
        stat_outside_racy_window(*cur_stat, now_ns)) {
        out.source_hit = true;
        out.source_text = std::move(snapshot.source_text);
        out.line_starts = std::move(snapshot.line_starts);
        out.skip_spans = std::move(snapshot.skip_spans);
        out.ast_bytes = std::move(snapshot.encoded_ast);
        out.ast_hit = (out.ast_bytes != nullptr);
        daemon_note_cache_hit();
        return true;
    }

    // Inside the 2-second racily-clean window (at store time or lookup time) or mtime-touched with
    // same size: read once from OS page cache and compare bytes.
    auto read = ReadBounded(canonical_path, source_limit);
    const auto st_after_read = QueryFileStat(canonical_path);
    if (read.status != BoundedRead::kOk) {
        return false;
    }
    if (read.text == snapshot.source_text) {
        if (st_after_read && *st_after_read == *cur_stat) {
            const std::lock_guard<std::mutex> lock(state().sources_mu);
            if (auto* entry = state().sources.get(key)) {
                if (entry->source_text == read.text) {
                    entry->stat = *cur_stat;
                    entry->stored_at_ns = now_ns;
                }
            }
        }
        out.source_hit = true;
        out.source_text = std::move(read.text);
        out.line_starts = std::move(snapshot.line_starts);
        out.skip_spans = std::move(snapshot.skip_spans);
        out.ast_bytes = std::move(snapshot.encoded_ast);
        out.ast_hit = (out.ast_bytes != nullptr);
        daemon_note_cache_hit();
        return true;
    }
    // File changed within the same mtime/size tick: invalidate stale cache entry and return fresh
    // bytes so caller avoids re-reading disk.
    {
        const std::lock_guard<std::mutex> lock(state().sources_mu);
        if (auto* entry = state().sources.get(key)) {
            if (entry->source_text == snapshot.source_text) {
                state().sources.erase(key);
            }
        }
    }
    const uint64_t misses = g_ast_miss_count.fetch_add(1, std::memory_order_relaxed) + 1;
    trace_ast_line("daemon-ast miss path=" + key +
                   " reason=content_changed misses=" + std::to_string(misses));
    out.source_text = std::move(read.text);
    return false;
}

bool daemon_lookup_module_source(const fs::path& canonical_path, size_t source_limit,
                                 ModuleSourceLookup& out) {
    out = ModuleSourceLookup{};
    ModuleAstLookup full;
    const bool hit = daemon_lookup_module_ast(canonical_path, source_limit, full);
    out.stat = full.stat;
    out.source_text = std::move(full.source_text);
    out.line_starts = std::move(full.line_starts);
    return hit;
}

bool daemon_decode_module_ast(const fs::path& canonical_path, const std::string& bytes,
                              size_t source_size, Module& out) {
    const std::string fault = ast_fault_mode();
    bool decoded_ok = false;
    if (fault == "truncate") {
        const size_t cut = bytes.size() / 2;
        decoded_ok = decode_module_ast(std::string_view(bytes).substr(0, cut), source_size, out);
    } else if (fault == "corrupt") {
        std::string broken = bytes;
        if (broken.size() > ast_codec_header_bytes) {
            broken[ast_codec_header_bytes + (broken.size() - ast_codec_header_bytes) / 2] ^= 0x5Au;
        } else if (!broken.empty()) {
            broken[0] ^= 0x5Au;
        }
        decoded_ok = decode_module_ast(broken, source_size, out);
    } else {
        decoded_ok = decode_module_ast(bytes, source_size, out);
    }
    if (!decoded_ok) {
        const uint64_t fallbacks =
            g_ast_corrupt_fallback_count.fetch_add(1, std::memory_order_relaxed) + 1;
        trace_ast_line("daemon-ast corrupt-fallback path=" + canonical_path.generic_string() +
                       " fallbacks=" + std::to_string(fallbacks));
        return false;
    }
    const uint64_t reuses = g_ast_reuse_count.fetch_add(1, std::memory_order_relaxed) + 1;
    daemon_note_cache_hit();
    trace_ast_line("daemon-ast hit path=" + canonical_path.generic_string() +
                   " reuse_count=" + std::to_string(reuses));
    return true;
}

void daemon_store_module_source(const fs::path& canonical_path, const FileStatMeta& stat,
                                const Source& source) {
    store_module_source_impl(canonical_path, stat, source, {}, nullptr, 0);
}

void daemon_store_module_ast(const fs::path& canonical_path, const FileStatMeta& stat,
                             const Source& source, const std::vector<Span>& skip_spans,
                             const Module& module) {
    if (!daemon_is_server_process() || !source.diagnostics.empty() || !source.warnings.empty()) {
        return;
    }
    auto encoded = encode_module_ast(module);
    std::shared_ptr<const std::string> blob;
    uint64_t node_count = 0;
    if (encoded) {
        node_count = encoded->node_count;
        blob = std::make_shared<const std::string>(std::move(encoded->bytes));
    }
    store_module_source_impl(canonical_path, stat, source, skip_spans, std::move(blob), node_count);
}

uint64_t daemon_ast_reuse_count() noexcept {
    return g_ast_reuse_count.load(std::memory_order_relaxed);
}

uint64_t daemon_ast_miss_count() noexcept {
    return g_ast_miss_count.load(std::memory_order_relaxed);
}

uint64_t daemon_ast_corrupt_fallback_count() noexcept {
    return g_ast_corrupt_fallback_count.load(std::memory_order_relaxed);
}

void daemon_reset_ast_reuse_count() noexcept {
    g_ast_reuse_count.store(0, std::memory_order_relaxed);
    g_ast_miss_count.store(0, std::memory_order_relaxed);
    g_ast_corrupt_fallback_count.store(0, std::memory_order_relaxed);
}

void daemon_note_ast_skip_mismatch(const std::filesystem::path& canonical_path) {
    const uint64_t misses = g_ast_miss_count.fetch_add(1, std::memory_order_relaxed) + 1;
    trace_ast_line("daemon-ast miss path=" + canonical_path.generic_string() +
                   " reason=skip_mismatch misses=" + std::to_string(misses));
}

bool daemon_ast_fault_injection_active() noexcept {
    try {
        return !ast_fault_mode().empty();
    } catch (...) {
        return false;
    }
}

// --- 2. Warm StatIndex Cache ---

bool daemon_lookup_stat_index(const fs::path& file, const Digest& secret,
                              std::unordered_map<std::string, StatIndexEntry>& out) {
    if (!daemon_is_server_process()) {
        return false;
    }
    const int64_t now_ns = wall_now_ns();
    const auto cur_stat = QueryFileStat(file);
    if (!cur_stat || !stat_cache_trustworthy(*cur_stat, now_ns)) {
        return false;
    }
    const std::string key = cache_key_with_secret(file, secret);
    const std::lock_guard<std::mutex> lock(state().stat_mu);
    if (auto* entry = state().stat_indices.get(key)) {
        if (entry->stat == *cur_stat && stat_cache_trustworthy(*cur_stat, entry->stored_at_ns)) {
            out = entry->entries;
            daemon_note_cache_hit();
            return true;
        }
    }
    return false;
}

void daemon_store_stat_index(const fs::path& file, const Digest& secret,
                             const std::unordered_map<std::string, StatIndexEntry>& entries) {
    if (!daemon_is_server_process()) {
        return;
    }
    const auto cur_stat = QueryFileStat(file);
    if (!cur_stat) {
        return;
    }
    CachedStatIndex item{*cur_stat, wall_now_ns(), entries};
    const size_t bytes = estimate_stat_index_bytes(item.entries);
    const std::string key = cache_key_with_secret(file, secret);
    const std::lock_guard<std::mutex> lock(state().stat_mu);
    state().stat_indices.put(key, std::move(item), bytes);
}

// --- 3. Warm Summary & Reach Cache ---

std::optional<SummaryFile> daemon_lookup_summary_file(const fs::path& file, const Digest& secret) {
    if (!daemon_is_server_process()) {
        return std::nullopt;
    }
    const int64_t now_ns = wall_now_ns();
    const auto cur_stat = QueryFileStat(file);
    if (!cur_stat || !stat_cache_trustworthy(*cur_stat, now_ns)) {
        return std::nullopt;
    }
    const std::string key = cache_key_with_secret(file, secret);
    const std::lock_guard<std::mutex> lock(state().summary_mu);
    if (auto* entry = state().summaries.get(key)) {
        if (entry->stat == *cur_stat && stat_cache_trustworthy(*cur_stat, entry->stored_at_ns)) {
            daemon_note_cache_hit();
            return entry->summary;
        }
    }
    return std::nullopt;
}

void daemon_store_summary_file(const fs::path& file, const Digest& secret,
                               const SummaryFile& summary) {
    if (!daemon_is_server_process()) {
        return;
    }
    const auto cur_stat = QueryFileStat(file);
    if (!cur_stat) {
        return;
    }
    CachedSummaryFile item{*cur_stat, wall_now_ns(), summary};
    const size_t bytes = estimate_summary_bytes(item.summary);
    const std::string key = cache_key_with_secret(file, secret);
    const std::lock_guard<std::mutex> lock(state().summary_mu);
    state().summaries.put(key, std::move(item), bytes);
}

std::optional<SummaryReachMap> daemon_lookup_summary_reach(const fs::path& file,
                                                           const Digest& secret) {
    if (!daemon_is_server_process()) {
        return std::nullopt;
    }
    const int64_t now_ns = wall_now_ns();
    const auto cur_stat = QueryFileStat(file);
    if (!cur_stat || !stat_cache_trustworthy(*cur_stat, now_ns)) {
        return std::nullopt;
    }
    const std::string key = cache_key_with_secret(file, secret);
    const std::lock_guard<std::mutex> lock(state().summary_mu);
    if (auto* entry = state().reaches.get(key)) {
        if (entry->stat == *cur_stat && stat_cache_trustworthy(*cur_stat, entry->stored_at_ns)) {
            daemon_note_cache_hit();
            return entry->reach;
        }
    }
    return std::nullopt;
}

void daemon_store_summary_reach(const fs::path& file, const Digest& secret,
                                const SummaryReachMap& reach) {
    if (!daemon_is_server_process()) {
        return;
    }
    const auto cur_stat = QueryFileStat(file);
    if (!cur_stat) {
        return;
    }
    CachedSummaryReach item{*cur_stat, wall_now_ns(), reach};
    const size_t bytes = estimate_reach_bytes(item.reach);
    const std::string key = cache_key_with_secret(file, secret);
    const std::lock_guard<std::mutex> lock(state().summary_mu);
    state().reaches.put(key, std::move(item), bytes);
}

// --- 4. Warm Checked Program Cache ---

std::unique_ptr<WarmProgramEntry> daemon_take_warm_program(const std::string& context_key) {
    if (!daemon_is_server_process()) {
        return nullptr;
    }
    const std::lock_guard<std::mutex> lock(state().program_mu);
    if (auto taken = state().programs.take(context_key)) {
        return std::move(*taken);
    }
    return nullptr;
}

bool daemon_capture_single_warm_stamp(const Unit& u, size_t source_limit, WarmUnitStamp& stamp) {
    stamp = WarmUnitStamp{};
    if (!u.source) {
        return false;
    }
    const int64_t now_ns = wall_now_ns();
    const fs::path upath(u.source->path);
    const auto st = QueryFileStat(upath);
    if (!st || st->size != u.source->text.size()) {
        return false;
    }
    const Digest compiled_digest = hash_bytes(u.source->text);
    // Reject mid-build edits (B1): unless we captured `read_stat` before reading AND it still
    // matches `st` AND `st` is safely outside the 2s mtime/ctime racy window, re-read disk
    // bytes right now and confirm both content digest and post-read stat match!
    const bool fast_verified =
        u.read_stat && *u.read_stat == *st && stat_outside_racy_window(*st, now_ns);
    if (!fast_verified) {
        const auto disk = ReadBounded(upath, source_limit);
        const auto st_after = QueryFileStat(upath);
        if (disk.status != BoundedRead::kOk || !st_after || *st_after != *st ||
            hash_bytes(disk.text) != compiled_digest) {
            return false;
        }
    }
    stamp.canonical_path = u.source->path;
    stamp.stat = *st;
    stamp.stored_at_ns = now_ns;
    stamp.compiled_raw_digest = compiled_digest;
    for (const auto& emb : u.embedded) {
        const fs::path epath(emb.path);
        const auto est = QueryFileStat(epath);
        if (!est || est->size != emb.bytes.size()) {
            return false;
        }
        const Digest emb_digest = hash_bytes(emb.bytes);
        const auto disk = ReadBounded(epath, embed_size_limit());
        const auto est_after = QueryFileStat(epath);
        if (disk.status != BoundedRead::kOk || !est_after || *est_after != *est ||
            hash_bytes(disk.text) != emb_digest) {
            return false;
        }
        stamp.embedded_stats.emplace_back(emb.path, *est, emb_digest);
    }
    return true;
}

bool daemon_capture_warm_non_root_stamps(const Program& program, size_t source_limit,
                                         std::vector<WarmUnitStamp>& out) {
    out.clear();
    if (program.units.size() < 2) {
        return false;
    }
    out.reserve(program.units.size() - 1);
    for (size_t i = 1; i < program.units.size(); ++i) {
        WarmUnitStamp stamp;
        if (!daemon_capture_single_warm_stamp(*program.units[i], source_limit, stamp)) {
            out.clear();
            return false;
        }
        out.push_back(std::move(stamp));
    }
    return true;
}

bool daemon_diff_warm_program(const WarmProgramEntry& entry, const Source& root_source,
                              size_t source_limit, size_t workers, WarmProgramDiff& diff) {
    diff = WarmProgramDiff{};
    if (!entry.program || entry.program->units.size() < 2 ||
        entry.non_root_stamps.size() + 1 != entry.program->units.size()) {
        return false;
    }
    const auto& root = *entry.program->units[0];
    if (!root.module.embeds.empty()) {
        return false;
    }
    // The loader also records bypassed re-export modules as embedded inputs.
    // A root with explicit embeds is ineligible, but unchanged re-exports are
    // safe to reuse. Validate their actual bytes on every edit (no root stamp).
    for (const auto& hop : root.embedded) {
        const fs::path path(hop.path);
        const auto before = QueryFileStat(path);
        if (!before || before->size != hop.bytes.size()) {
            return false;
        }
        const auto disk = ReadBounded(path, source_limit);
        if (disk.status != BoundedRead::kOk || disk.text != hop.bytes ||
            QueryFileStat(path) != before) {
            return false;
        }
    }
    diff.root_dirty = entry.root_stubbed || !entry.root_source ||
                      entry.root_source->path != root_source.path ||
                      entry.root_source->text != root_source.text;

    const int64_t now_ns = wall_now_ns();
    const size_t unit_count = entry.non_root_stamps.size();
    std::atomic<bool> ok{true};
    std::vector<std::optional<DirtyNonRootUnit>> dirty_slots(unit_count);
    std::vector<std::optional<std::pair<FileStatMeta, int64_t>>> refreshed_slots(unit_count);

    // Validate all non-root source files and embedded files (stat + 2s racily-clean content check).
    // Embedded file drift or shipped_std drift or deleted/too-large file => full miss (`ok =
    // false`). User non-root source content change => classified as dirty in `dirty_slots[idx]`.
    const auto check_unit = [&](size_t idx) {
        if (!ok.load(std::memory_order_relaxed)) {
            return false;
        }
        const auto& stamp = entry.non_root_stamps[idx];
        const auto& unit = *entry.program->units[idx + 1];
        if (!unit.source) {
            ok.store(false, std::memory_order_relaxed);
            return false;
        }
        // Embedded files must all remain identical; any change forces a full miss.
        if (stamp.embedded_stats.size() != unit.embedded.size()) {
            ok.store(false, std::memory_order_relaxed);
            return false;
        }
        for (size_t e = 0; e < stamp.embedded_stats.size(); ++e) {
            const auto& [epath, estat, edigest] = stamp.embedded_stats[e];
            const auto cur_estat = QueryFileStat(fs::path(epath));
            if (!cur_estat || *cur_estat != estat) {
                ok.store(false, std::memory_order_relaxed);
                return false;
            }
            if (!stat_outside_racy_window(*cur_estat, stamp.stored_at_ns) ||
                !stat_outside_racy_window(*cur_estat, now_ns)) {
                const auto read = ReadBounded(fs::path(epath), embed_size_limit());
                if (read.status != BoundedRead::kOk || hash_bytes(read.text) != edigest ||
                    read.text != unit.embedded[e].bytes) {
                    ok.store(false, std::memory_order_relaxed);
                    return false;
                }
            }
        }

        const fs::path upath(stamp.canonical_path);
        const auto cur_stat = QueryFileStat(upath);
        if (!cur_stat || cur_stat->size > source_limit) {
            ok.store(false, std::memory_order_relaxed);
            return false;
        }
        if (*cur_stat == stamp.stat && stat_outside_racy_window(*cur_stat, stamp.stored_at_ns) &&
            stat_outside_racy_window(*cur_stat, now_ns)) {
            return true; // clean with zero file reads!
        }

        // Either stat drifted (edit or touch) or inside 2s racily-clean window: read once.
        const int64_t read_start_ns = wall_now_ns();
        auto read = ReadBounded(upath, source_limit);
        const auto post_stat = QueryFileStat(upath);
        if (read.status != BoundedRead::kOk) {
            ok.store(false, std::memory_order_relaxed);
            return false;
        }
        const Digest raw_digest = hash_bytes(read.text);
        if (raw_digest == stamp.compiled_raw_digest && read.text == unit.source->text) {
            // Bytes unchanged (touch or racily-clean match): refresh stat + stored_at_ns so this
            // clean file can re-enter the zero-read stat fast path once outside the 2s window.
            if (post_stat && *post_stat == *cur_stat &&
                (*cur_stat != stamp.stat ||
                 !stat_outside_racy_window(*cur_stat, stamp.stored_at_ns))) {
                refreshed_slots[idx] = std::pair<FileStatMeta, int64_t>{*cur_stat, read_start_ns};
            }
            return true;
        }
        // Content changed! Shipped stdlib edits always force a full miss.
        if (unit.shipped_std) {
            ok.store(false, std::memory_order_relaxed);
            return false;
        }
        DirtyNonRootUnit dirty;
        dirty.unit_index = idx + 1;
        dirty.stat = (post_stat && *post_stat == *cur_stat) ? *cur_stat : FileStatMeta{};
        dirty.source_text = std::move(read.text);
        dirty.raw_digest = raw_digest;
        dirty_slots[idx] = std::move(dirty);
        return true;
    };

    if (unit_count >= 16 && workers > 1) {
        const auto escaped = RunPool(std::min(workers, unit_count), unit_count, check_unit);
        for (const auto& e : escaped) {
            if (e) {
                return false;
            }
        }
    } else {
        for (size_t i = 0; i < unit_count; ++i) {
            if (!check_unit(i)) {
                return false;
            }
        }
    }
    if (!ok.load(std::memory_order_relaxed)) {
        return false;
    }

    // Validate all deduplicated filesystem probes (imports, negative lookups, dir listings).
    const size_t probe_count = entry.unique_probes.size();
    const auto check_probe = [&](size_t idx) {
        if (!ok.load(std::memory_order_relaxed)) {
            return false;
        }
        const auto& probe = entry.unique_probes[idx];
        if (EvaluateProbe(probe) != probe.result) {
            ok.store(false, std::memory_order_relaxed);
            return false;
        }
        return true;
    };
    if (probe_count >= 32 && workers > 1) {
        const auto escaped = RunPool(std::min(workers, probe_count), probe_count, check_probe);
        for (const auto& e : escaped) {
            if (e) {
                return false;
            }
        }
    } else {
        for (size_t i = 0; i < probe_count; ++i) {
            if (!check_probe(i)) {
                return false;
            }
        }
    }
    if (!ok.load(std::memory_order_relaxed)) {
        return false;
    }

    for (size_t idx = 0; idx < unit_count; ++idx) {
        if (dirty_slots[idx]) {
            diff.dirty_non_root.push_back(std::move(*dirty_slots[idx]));
        } else if (refreshed_slots[idx]) {
            diff.refreshed_stamps.emplace_back(idx + 1, refreshed_slots[idx]->first,
                                               refreshed_slots[idx]->second);
        }
    }
    diff.usable = true;
    return true;
}

bool daemon_validate_warm_program(const WarmProgramEntry& entry, size_t source_limit,
                                  size_t workers) {
    Source dummy_root;
    if (entry.root_source) {
        dummy_root.path = entry.root_source->path;
        dummy_root.text = entry.root_source->text;
    }
    WarmProgramDiff diff;
    return daemon_diff_warm_program(entry, dummy_root, source_limit, workers, diff) &&
           diff.dirty_non_root.empty();
}

void daemon_store_warm_program(std::unique_ptr<WarmProgramEntry> entry) {
    if (!daemon_is_server_process() || !entry || !entry->program || entry->context_key.empty()) {
        return;
    }
    const size_t bytes = estimate_warm_program_bytes(*entry);
    const std::string key = entry->context_key;
    const std::lock_guard<std::mutex> lock(state().program_mu);
    state().programs.put(key, std::move(entry), bytes);
}

// --- 5. In-memory Decoded Snapshot Cache (`std.cxmod` & `.cxpkgmod`) ---

std::optional<StdSnapshot> daemon_lookup_std_snapshot(const Digest& secret,
                                                      const Digest& expected_context_digest,
                                                      const Digest& content_mac, size_t byte_size) {
    if (!daemon_is_server_process()) {
        return std::nullopt;
    }
    const std::string key =
        std_snapshot_mem_key(secret, expected_context_digest, content_mac, byte_size);
    std::shared_ptr<const StdSnapshot> hit_snap;
    {
        const std::lock_guard<std::mutex> lock(state().snapshot_mu);
        if (auto* entry = state().std_snapshots.get(key)) {
            hit_snap = entry->snapshot;
        }
    }
    if (hit_snap) {
        const uint64_t hits = g_snapshot_mem_hit_count.fetch_add(1, std::memory_order_relaxed) + 1;
        daemon_note_cache_hit();
        trace_snapshot_line("daemon-snapshot hit kind=std bytes=" + std::to_string(byte_size) +
                            " daemon_snapshot_mem_hit=" + std::to_string(hits));
        return *hit_snap;
    }
    const uint64_t misses = g_snapshot_mem_miss_count.fetch_add(1, std::memory_order_relaxed) + 1;
    trace_snapshot_line("daemon-snapshot miss kind=std reason=not_cached misses=" +
                        std::to_string(misses));
    return std::nullopt;
}

void daemon_store_std_snapshot(const Digest& secret, const Digest& expected_context_digest,
                               const Digest& content_mac, size_t byte_size,
                               const StdSnapshot& snapshot) {
    if (!daemon_is_server_process()) {
        return;
    }
    const std::string key =
        std_snapshot_mem_key(secret, expected_context_digest, content_mac, byte_size);
    const size_t est_bytes = estimate_std_snapshot_bytes(snapshot);
    CachedStdSnapshot item;
    item.snapshot = std::make_shared<const StdSnapshot>(snapshot);
    {
        const std::lock_guard<std::mutex> lock(state().snapshot_mu);
        state().std_snapshots.put(key, std::move(item), est_bytes);
    }
    trace_snapshot_line("daemon-snapshot store kind=std bytes=" + std::to_string(est_bytes));
}

bool daemon_lookup_package_snapshot(const fs::path& file, const Digest& secret,
                                    std::string_view expected_package_id,
                                    const Digest& expected_context_digest, size_t max_bytes,
                                    PackageSnapshotLookup& out) {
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
    if (cur_stat->size > max_bytes) {
        return false;
    }
    const std::string key =
        pkg_snapshot_mem_key(key_path, secret, expected_package_id, expected_context_digest);

    CachedPackageSnapshot cached;
    bool found = false;
    bool stat_exact = false;
    std::string miss_reason = "not_cached";
    {
        const std::lock_guard<std::mutex> lock(state().snapshot_mu);
        if (auto* entry = state().pkg_snapshots.get(key)) {
            if (entry->stat == *cur_stat) {
                cached = *entry;
                found = true;
                stat_exact = true;
            } else if (entry->stat.size == cur_stat->size) {
                cached = *entry;
                found = true;
                stat_exact = false;
            } else {
                state().pkg_snapshots.erase(key);
                miss_reason = "size_changed";
            }
        }
    }
    if (!found || !cached.snapshot) {
        const uint64_t misses =
            g_snapshot_mem_miss_count.fetch_add(1, std::memory_order_relaxed) + 1;
        trace_snapshot_line("daemon-snapshot miss kind=pkg path=" + key_path.generic_string() +
                            " reason=" + miss_reason + " misses=" + std::to_string(misses));
        return false;
    }

    const int64_t now_ns = wall_now_ns();
    if (stat_exact && stat_outside_racy_window(*cur_stat, cached.stored_at_ns) &&
        stat_outside_racy_window(*cur_stat, now_ns)) {
        const uint64_t hits = g_snapshot_mem_hit_count.fetch_add(1, std::memory_order_relaxed) + 1;
        daemon_note_cache_hit();
        trace_snapshot_line("daemon-snapshot hit kind=pkg path=" + key_path.generic_string() +
                            " fast_stat=1 daemon_snapshot_mem_hit=" + std::to_string(hits));
        out.hit = true;
        out.snapshot = *cached.snapshot;
        return true;
    }

    // Inside the 2-second racily-clean window or mtime/ctime touched with same size: read once and
    // verify exact BLAKE3 content digest before trusting cache.
    auto raw = read_regular_cache_file(key_path, "package snapshot file", max_bytes);
    const auto post_stat = QueryFileStat(key_path);
    if (!raw) {
        const std::lock_guard<std::mutex> lock(state().snapshot_mu);
        state().pkg_snapshots.erase(key);
        return false;
    }
    const Digest disk_digest = hash_bytes(*raw);
    if (DigestEqual(disk_digest, cached.content_digest)) {
        if (post_stat && *post_stat == *cur_stat) {
            const std::lock_guard<std::mutex> lock(state().snapshot_mu);
            if (auto* entry = state().pkg_snapshots.get(key)) {
                if (DigestEqual(entry->content_digest, disk_digest)) {
                    entry->stat = *cur_stat;
                    entry->stored_at_ns = now_ns;
                }
            }
        }
        const uint64_t hits = g_snapshot_mem_hit_count.fetch_add(1, std::memory_order_relaxed) + 1;
        daemon_note_cache_hit();
        trace_snapshot_line("daemon-snapshot hit kind=pkg path=" + key_path.generic_string() +
                            " fast_stat=0 daemon_snapshot_mem_hit=" + std::to_string(hits));
        out.hit = true;
        out.snapshot = *cached.snapshot;
        return true;
    }

    // File bytes changed: invalidate stale entry immediately and pass fresh bytes to caller.
    {
        const std::lock_guard<std::mutex> lock(state().snapshot_mu);
        if (auto* entry = state().pkg_snapshots.get(key)) {
            if (DigestEqual(entry->content_digest, cached.content_digest)) {
                state().pkg_snapshots.erase(key);
            }
        }
    }
    const uint64_t misses = g_snapshot_mem_miss_count.fetch_add(1, std::memory_order_relaxed) + 1;
    trace_snapshot_line("daemon-snapshot miss kind=pkg path=" + key_path.generic_string() +
                        " reason=content_changed misses=" + std::to_string(misses));
    out.stat = (post_stat && *post_stat == *cur_stat) ? post_stat : std::nullopt;
    out.fresh_bytes = std::move(*raw);
    out.fresh_digest = disk_digest;
    return false;
}

void daemon_store_package_snapshot(const fs::path& file, const Digest& secret,
                                   std::string_view expected_package_id,
                                   const Digest& expected_context_digest, const FileStatMeta& stat,
                                   const Digest& content_digest, const PackageSnapshot& snapshot) {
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
    const std::string key =
        pkg_snapshot_mem_key(key_path, secret, expected_package_id, expected_context_digest);
    const size_t est_bytes = estimate_package_snapshot_bytes(snapshot);
    CachedPackageSnapshot item;
    item.stat = stat;
    item.stored_at_ns = wall_now_ns();
    item.content_digest = content_digest;
    item.snapshot = std::make_shared<const PackageSnapshot>(snapshot);
    {
        const std::lock_guard<std::mutex> lock(state().snapshot_mu);
        state().pkg_snapshots.put(key, std::move(item), est_bytes);
    }
    trace_snapshot_line("daemon-snapshot store kind=pkg path=" + key_path.generic_string() +
                        " bytes=" + std::to_string(est_bytes));
}

uint64_t daemon_snapshot_mem_hit_count() noexcept {
    return g_snapshot_mem_hit_count.load(std::memory_order_relaxed);
}

uint64_t daemon_snapshot_mem_miss_count() noexcept {
    return g_snapshot_mem_miss_count.load(std::memory_order_relaxed);
}

void daemon_reset_snapshot_mem_counts() noexcept {
    g_snapshot_mem_hit_count.store(0, std::memory_order_relaxed);
    g_snapshot_mem_miss_count.store(0, std::memory_order_relaxed);
}

// --- Management & stats ---

void daemon_note_cache_hit() noexcept {
    g_request_hit.store(true, std::memory_order_relaxed);
}

bool daemon_consume_cache_hit() noexcept {
    return g_request_hit.exchange(false, std::memory_order_acq_rel);
}

uint64_t daemon_cache_total_entries() {
    uint64_t total = 0;
    {
        const std::lock_guard<std::mutex> lock(state().sources_mu);
        total += state().sources.size();
    }
    {
        const std::lock_guard<std::mutex> lock(state().stat_mu);
        total += state().stat_indices.size();
    }
    {
        const std::lock_guard<std::mutex> lock(state().summary_mu);
        total += state().summaries.size() + state().reaches.size();
    }
    {
        const std::lock_guard<std::mutex> lock(state().program_mu);
        total += state().programs.size();
    }
    {
        const std::lock_guard<std::mutex> lock(state().snapshot_mu);
        total += state().std_snapshots.size() + state().pkg_snapshots.size();
    }
    return total;
}

void daemon_register_extra_evict_hook(DaemonExtraEvictHook hook) {
    if (!hook) {
        return;
    }
    const std::lock_guard<std::mutex> lock(state().hooks_mu);
    state().extra_evict_hooks.push_back(hook);
}

void daemon_cache_evict_all() {
    {
        const std::lock_guard<std::mutex> lock(state().sources_mu);
        state().sources.clear();
    }
    {
        const std::lock_guard<std::mutex> lock(state().stat_mu);
        state().stat_indices.clear();
    }
    {
        const std::lock_guard<std::mutex> lock(state().summary_mu);
        state().summaries.clear();
        state().reaches.clear();
    }
    {
        const std::lock_guard<std::mutex> lock(state().program_mu);
        state().programs.clear();
    }
    {
        const std::lock_guard<std::mutex> lock(state().snapshot_mu);
        state().std_snapshots.clear();
        state().pkg_snapshots.clear();
    }
    std::vector<DaemonExtraEvictHook> hooks;
    {
        const std::lock_guard<std::mutex> lock(state().hooks_mu);
        hooks = state().extra_evict_hooks;
    }
    for (const auto hook : hooks) {
        hook();
    }
}

} // namespace crux
