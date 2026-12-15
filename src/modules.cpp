#include "codegen/cgu.hpp"
#include "codegen/link.hpp"
#include "codegen/pool.hpp"
#include "config.hpp"
#include "crux.hpp"
#include "daemon_cache.hpp"
#include "diagnostic_rules.hpp"
#include "progress.hpp"
#include "stage_timer.hpp"
#include "std_snapshot.hpp"
#include "target.hpp"
#include "utf8.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <set>
#include <stdexcept>
#include <utility>

namespace crux {
namespace fs = std::filesystem;
namespace {
std::string import_spelling(const std::string& path) {
    std::string result;
    for (char c : path) {
        if (c == '.') {
            result += "::";
        } else {
            result += c;
        }
    }
    return result;
}
} // namespace

// Check the written declaration even when the caller has already prefixed a package ID.
// Shipped imports are resolved under std_root(). Entry files use shipped_std_entry().
void refuse_std_only(const Unit& unit) {
    if (!unit.shipped_std && unit.module.declared_std_root.end != 0) {
        unit.source->fail("E0116",
                          "only the shipped standard library can declare modules under the "
                          "reserved root 'std'; rename the first module component",
                          unit.module.declared_std_root);
    }
    if (!unit.shipped_std && !unit.module.std_only.empty()) {
        unit.source->fail("E0111", "pub(std) is reserved for the shipped std; use pub",
                          unit.module.std_only.begin()->second);
    }
}

namespace {
class Loader final {
    Source& entry;
    fs::path root;
    Program program;
    const SourcePlan* source_plan;
    std::map<std::string, size_t> names;
    std::set<size_t> active, complete;
    const SourceProvider* sources = nullptr;
    // P2 b4 slice 2: bodies an import's module summary lets the loader leave unlexed.
    const BodySkips* body_skips = nullptr;
    // Phase 8A: verified binary precompiled `shipped_std` snapshot (`std.cxmod`), plus L4.9
    // per-package checked snapshots (`.cxpkgmod`).
    const StdSnapshot* std_snapshot = nullptr;
    const std::unordered_map<std::string, const PackageSnapshot*>* pkg_snapshots = nullptr;
    const std::unordered_map<std::string, fs::path>* pkg_roots = nullptr;
    std::string root_pkg_label_override;
    int64_t snapshot_now_ns = 0;
    std::shared_ptr<StdSnapshotHydration> snapshot_hydration;
    bool decl_only_std = false;
    // Lexes + parses an imported file, its summarized bodies left lazy when it can; any
    // surprise there (a diagnostic, an unconsumed skip) falls back to the full parse.
    // Touches only `source` and `module` (and body_skips' locked key cache): the prefetch
    // workers run it in parallel.
    void lex_and_parse(Source& source, Module& module, std::vector<Span>* used_skips = nullptr,
                       bool decl_only = false) const {
        if (used_skips) {
            used_skips->clear();
        }
        if (decl_only) {
            StageScope lex_scope("load_modules.lex");
            auto tokens = lex(source);
            lex_scope.stop();
            StageScope parse_scope("load_modules.parse");
            module = parse_decl_only(source, tokens);
            parse_scope.stop();
            if (used_skips) {
                for (const auto& f : module.functions) {
                    if (f.lazy_body.end != 0) {
                        used_skips->push_back(f.lazy_body);
                    }
                }
            }
            return;
        }
        if (body_skips) {
            const auto spans = body_skips->skips(source);
            if (!spans.empty()) {
                const size_t diagnostics = source.diagnostics.size();
                const size_t warnings = source.warnings.size();
                bool taken = false;
                try {
                    StageScope lex_scope("load_modules.lex");
                    auto tokens = lex_skipping(source, spans);
                    lex_scope.stop();
                    if (tokens) {
                        StageScope parse_scope("load_modules.parse");
                        module = parse(source, *tokens);
                        parse_scope.stop();
                        const auto lazy =
                            std::ranges::count_if(module.functions, [](const Function& f) {
                                return f.lazy_body.end != 0;
                            });
                        taken = source.diagnostics.size() == diagnostics &&
                                source.warnings.size() == warnings &&
                                static_cast<size_t>(lazy) == spans.size();
                    }
                } catch (const Stop&) {
                    taken = false; // a syntax error the full parse below reports
                }
                if (taken) {
                    if (used_skips) {
                        *used_skips = spans;
                    }
                    return;
                }
                source.diagnostics.resize(diagnostics);
                source.warnings.resize(warnings);
                module = Module{};
            }
        }
        StageScope lex_scope("load_modules.lex");
        auto tokens = lex(source);
        lex_scope.stop();
        StageScope parse_scope("load_modules.parse");
        module = parse(source, tokens);
        parse_scope.stop();
    }
    static bool same_skip_spans(const std::vector<Span>& a, const std::vector<Span>& b) noexcept {
        if (a.size() != b.size()) {
            return false;
        }
        for (size_t i = 0; i < a.size(); ++i) {
            if (a[i].start != b[i].start || a[i].end != b[i].end) {
                return false;
            }
        }
        return true;
    }
    bool try_reuse_module_ast(const fs::path& canonical_path, const ModuleAstLookup& cached,
                              const Source& source, Module& module) const {
        if (!cached.source_hit || !cached.ast_hit || !cached.ast_bytes) {
            return false;
        }
        const std::vector<Span> wanted_skips =
            body_skips ? body_skips->skips(source) : std::vector<Span>{};
        if (!same_skip_spans(cached.skip_spans, wanted_skips)) {
            daemon_note_ast_skip_mismatch(canonical_path);
            return false;
        }
        return daemon_decode_module_ast(canonical_path, *cached.ast_bytes, source.text.size(),
                                        module);
    }
    // load_program_partial (D245): an import that stops in the module it loads (a syntax error
    // there, an error reported in that unit) is dropped like any failed import, not fatal.
    bool partial = false;
    // P2 b3 (D-P2.40): parallel load. Before the import walk, waves of frontend worker threads
    // read, validate, lex and parse every file the imports may name (paths guessed without
    // probing or logging), and answer the walk's filesystem probes for those paths. The walk
    // stays serial and unchanged: where it resolved a path a worker already answered it takes
    // that answer (or that parse) instead of asking the filesystem (or parsing) itself, so the
    // diagnostics, the inputs log and the unit order are exactly the serial load's. A guess the
    // walk never resolves is dropped unused. Overlays (LSP) and partial loads stay serial.
    struct Candidate {
        fs::path path;
        std::string package; // package whose module root resolves the file's own imports
        bool is_std = false; // true only for `std` / `std.*` guesses under `std_root()`
    };
    struct Fetched {
        Candidate candidate;
        std::error_code exists_error, regular_error, canonical_error, weak_error;
        bool exists = false, regular = false, parsed = false, stopped = false;
        bool answered = false; // fetch() returned: a task that threw or never ran stays false
        fs::path canonical, weak;
        std::optional<bool> entry_equivalent; // canonical vs the package's entry file
        std::optional<FileStatMeta> read_stat;
        std::unique_ptr<Source> source;
        Module module;
        bool from_snapshot = false;
        bool snapshot_stale = false;
        std::vector<Span> inactive_spans;
        StdSnapshotUnitFixups fixups;
    };
    template <typename T> struct Answer {
        T value{};
        std::error_code error;
    };
    std::map<fs::path, Answer<bool>> exists_memo, regular_memo;
    std::map<fs::path, Answer<fs::path>> canonical_memo, weak_memo;
    std::map<std::pair<fs::path, fs::path>, bool> equivalent_memo;
    struct Parsed {
        std::unique_ptr<Source> source;
        Module module;
        std::optional<FileStatMeta> read_stat;
        bool stopped = false; // validate / lex / parse threw Stop (diagnostics in source)
        bool from_snapshot = false;
        std::vector<Span> inactive_spans;
        StdSnapshotUnitFixups fixups;
        bool target_selected = false;
        std::string selected_package;
    };
    // NOLINTNEXTLINE(bugprone-exception-escape): map move allocates on MSVC
    struct ExportSummary {
        bool usable = false;
        std::string package_id;
        std::string module_name;
        fs::path canonical_path;
        std::string hop_source_bytes;
        StdSnapshotExportHop hop_meta;
        bool has_hop_meta = false;
        std::unordered_set<std::string> own_decls;
        std::unordered_set<std::string> pkg_only_decls;
        std::unordered_map<std::string, std::string> pub_reexports;
        std::unordered_set<std::string> non_pub_imports;
    };
    std::map<std::string, Parsed> prefetched; // by canonical path, until the walk takes it
    StringUnorderedMap<ExportSummary> export_summary_cache;
    std::map<std::pair<std::string, std::string>, StdSnapshotExportRoute> discovered_export_routes;
    std::map<std::string, FileIdentity> entry_identities; // package id -> its entry file's
    std::map<std::string, FileStatMeta> entry_stats;      // package id -> its entry file's stat
    // The paths request() + load() may resolve `name` to from a unit of `package` (local file,
    // dependency file or entry, std file); extra guesses only cost a probe.
    void guess(const std::string& package, const std::string& name,
               std::vector<Candidate>& out) const {
        const auto push_rel = [&](const fs::path& base, std::string logical,
                                  const std::string& pkg_id, bool is_std = false) {
            std::replace(logical.begin(), logical.end(), '.', '/');
            out.push_back({base / (logical + ".agni"), pkg_id, is_std});
            if (!is_std) {
                out.push_back({base / (logical + ".cx"), pkg_id, false});
            }
        };
        if (!source_plan) {
            push_rel(root, name, package);
        } else {
            const auto& owner = source_plan->packages.at(package);
            push_rel(owner.source_root, name, package);
            const auto dot = name.find('.');
            if (auto found = owner.dependencies.find(name.substr(0, dot));
                found != owner.dependencies.end()) {
                const auto& target = source_plan->packages.at(found->second);
                if (dot == std::string::npos) {
                    if (!target.entry.empty()) {
                        out.push_back({target.entry, found->second});
                    }
                } else {
                    push_rel(target.source_root, name.substr(dot + 1), found->second);
                }
            }
        }
        if ((name == "std" || name.starts_with("std.")) && !std_root().empty()) {
            push_rel(std_root(), name, package, true);
        }
    }
    void guess_imports(const Module& module, const std::string& package,
                       std::vector<Candidate>& out) const {
        for (const auto& import : module.imports) {
            if (import.path == Type::string_view_path || import.path == Type::cstr_path ||
                import.path == Type::wstr_path) {
                continue;
            }
            guess(package, import.path, out);
            if (const auto dot = import.path.find_last_of('.'); dot != std::string::npos) {
                guess(package, import.path.substr(0, dot), out); // `import m::Item;`
            }
        }
    }
    bool resolve_snapshot_bundle(bool is_std, const std::string& package_id,
                                 const StdSnapshot*& out_bundle, fs::path& out_root) const {
        if (is_std) {
            if (!std_snapshot || std_root().empty()) {
                return false;
            }
            out_bundle = std_snapshot;
            out_root = std_root();
            return true;
        }
        if (!pkg_snapshots || !pkg_roots || package_id.empty()) {
            return false;
        }
        const auto sit = pkg_snapshots->find(package_id);
        const auto rit = pkg_roots->find(package_id);
        if (sit == pkg_snapshots->end() || !sit->second || rit == pkg_roots->end() ||
            rit->second.empty()) {
            return false;
        }
        out_bundle = &sit->second->bundle;
        out_root = rit->second;
        return true;
    }
    bool try_decode_snapshot_unit(bool is_std, const std::string& package_id,
                                  const fs::path& canonical, Source& out_src, Module& out_mod,
                                  std::vector<Span>& out_inactive,
                                  StdSnapshotUnitFixups& out_fixups, FileStatMeta& out_stat,
                                  bool& stale_on_disk) const {
        const StdSnapshot* bundle = nullptr;
        fs::path snap_root;
        if (!resolve_snapshot_bundle(is_std, package_id, bundle, snap_root) ||
            !within_root(canonical, snap_root)) {
            return false;
        }
        const fs::path rel = canonical.lexically_relative(snap_root);
        if (rel.empty() || *rel.begin() == "..") {
            return false;
        }
        const auto snap_idx = bundle->find_rel_path(rel.generic_string());
        if (!snap_idx) {
            return false;
        }
        if (!verify_std_snapshot_unit_fresh(bundle->units[*snap_idx], canonical, snapshot_now_ns,
                                            out_stat)) {
            stale_on_disk = true;
            return false;
        }
        if (!bundle->decode_unit(*snap_idx, canonical, out_src, out_mod, out_inactive,
                                 out_fixups)) {
            stale_on_disk = true;
            return false;
        }
        return true;
    }
    // One guess, on a worker: only `fetched` and the file's own Source / Module are written.
    // The filesystem calls serialize on Windows (4 threads ran a 1M wave as fast as 32), so each
    // answer costs one call where it can: one status for exists + regular, the canonical path's
    // weakly_canonical is itself (canonical is idempotent), the entry's identity is read once.
    void fetch(Fetched& fetched) const {
        const auto& path = fetched.candidate.path;
        // Test hook (P2 b6): CRUX_INTERNAL_PREFETCH_FAULT=<file name> throws from this guess's
        // task, so test_prefetch_fault_refetches shows the walk asks the filesystem itself.
        static const auto fault = environment_value("CRUX_INTERNAL_PREFETCH_FAULT");
        if (fault && path.filename().string() == *fault) {
            throw std::runtime_error("CRUX_INTERNAL_PREFETCH_FAULT");
        }
        const StdSnapshot* direct_bundle = nullptr;
        fs::path direct_root;
        if (resolve_snapshot_bundle(fetched.candidate.is_std, fetched.candidate.package,
                                    direct_bundle, direct_root) &&
            within_root(path, direct_root)) {
            const fs::path rel = path.lexically_relative(direct_root);
            if (!rel.empty() && *rel.begin() != "..") {
                if (const auto snap_idx = direct_bundle->find_rel_path(rel.generic_string())) {
                    const auto& snap_entry = direct_bundle->units[*snap_idx];
                    const fs::path canonical =
                        (direct_root / fs::path(snap_entry.rel_path)).make_preferred();
                    auto snap_src = std::make_unique<Source>();
                    FileStatMeta snap_stat{};
                    if (verify_std_snapshot_unit_fresh(snap_entry, canonical, snapshot_now_ns,
                                                       snap_stat) &&
                        direct_bundle->decode_unit(*snap_idx, canonical, *snap_src, fetched.module,
                                                   fetched.inactive_spans, fetched.fixups)) {
                        fetched.exists = true;
                        fetched.regular = true;
                        fetched.canonical = canonical;
                        fetched.weak = canonical;
                        if (const auto found_st = entry_stats.find(fetched.candidate.package);
                            found_st != entry_stats.end() &&
                            (snap_stat.file_id_lo != 0 || snap_stat.file_id_hi != 0) &&
                            (found_st->second.file_id_lo != 0 ||
                             found_st->second.file_id_hi != 0) &&
                            (snap_stat.dev != found_st->second.dev ||
                             snap_stat.file_id_lo != found_st->second.file_id_lo ||
                             snap_stat.file_id_hi != found_st->second.file_id_hi)) {
                            fetched.entry_equivalent = false;
                        } else if (const auto found_id =
                                       entry_identities.find(fetched.candidate.package);
                                   found_id != entry_identities.end()) {
                            if (const auto identity = file_identity(fetched.canonical)) {
                                fetched.entry_equivalent = *identity == found_id->second;
                            }
                        }
                        fetched.source = std::move(snap_src);
                        fetched.read_stat = snap_stat;
                        fetched.from_snapshot = true;
                        fetched.parsed = true;
                        return;
                    }
                    fetched.snapshot_stale = true;
                }
            }
        }
        const auto status = fs::status(path, fetched.exists_error);
        fetched.exists = fs::exists(status);
        if (fs::status_known(status)) {
            fetched.exists_error.clear(); // as fs::exists(path, error): a missing file is no error
        }
        if (fetched.exists_error || !fetched.exists) {
            return;
        }
        fetched.regular = fs::is_regular_file(status);
        if (!fetched.regular) {
            return;
        }
        fetched.canonical = fs::canonical(path, fetched.canonical_error);
        if (fetched.canonical_error) {
            return;
        }
        fetched.weak = fetched.canonical;
        if (const auto found = entry_identities.find(fetched.candidate.package);
            found != entry_identities.end()) {
            if (const auto identity = file_identity(fetched.canonical)) {
                fetched.entry_equivalent = *identity == found->second;
            }
        }
        if (!fetched.snapshot_stale) {
            auto snap_src = std::make_unique<Source>();
            FileStatMeta snap_stat{};
            if (try_decode_snapshot_unit(fetched.candidate.is_std, fetched.candidate.package,
                                         fetched.canonical, *snap_src, fetched.module,
                                         fetched.inactive_spans, fetched.fixups, snap_stat,
                                         fetched.snapshot_stale)) {
                fetched.source = std::move(snap_src);
                fetched.read_stat = snap_stat;
                fetched.from_snapshot = true;
                fetched.parsed = true;
                return;
            }
        }
        ModuleAstLookup cached;
        const bool source_cached =
            daemon_lookup_module_ast(fetched.canonical, source_size_limit(), cached);
        fetched.read_stat = cached.stat;
        if (source_cached) {
            fetched.source = std::make_unique<Source>(
                Source{fetched.canonical.string(), std::move(cached.source_text), {}});
            fetched.source->line_starts = std::move(cached.line_starts);
            fetched.source->indexed_size = fetched.source->text.size();
        } else if (!cached.source_text.empty()) {
            fetched.source = std::make_unique<Source>(
                Source{fetched.canonical.string(), std::move(cached.source_text), {}});
        } else {
            auto read = read_bounded(fetched.canonical, source_size_limit());
            if (read.status != BoundedRead::Ok) {
                return; // the walk reads it again and reports
            }
            fetched.source = std::make_unique<Source>(
                Source{fetched.canonical.string(), std::move(read.text), {}});
        }
        bool ast_reused = false;
        const bool decl_only = decl_only_std && fetched.candidate.is_std;
        std::vector<Span> used_skips;
        try {
            ast_reused =
                try_reuse_module_ast(fetched.canonical, cached, *fetched.source, fetched.module);
            if (!ast_reused) {
                if (!source_cached) {
                    fetched.source->validate();
                }
                lex_and_parse(*fetched.source, fetched.module, &used_skips, decl_only);
            }
        } catch (const Stop&) {
            fetched.stopped = true;
        }
        if (!decl_only && !ast_reused && !fetched.stopped && cached.stat &&
            !daemon_ast_fault_injection_active()) {
            daemon_store_module_ast(fetched.canonical, *cached.stat, *fetched.source, used_skips,
                                    fetched.module);
        }
        fetched.parsed = true;
    }
    // Main thread, after a wave: the answers into the memos, the parses into `prefetched`.
    void keep(Fetched& fetched) {
        const auto& path = fetched.candidate.path;
        exists_memo.try_emplace(path, Answer<bool>{fetched.exists, fetched.exists_error});
        if (fetched.exists_error || !fetched.exists) {
            return;
        }
        regular_memo.try_emplace(path, Answer<bool>{fetched.regular, fetched.regular_error});
        if (fetched.regular_error || !fetched.regular) {
            return;
        }
        canonical_memo.try_emplace(path,
                                   Answer<fs::path>{fetched.canonical, fetched.canonical_error});
        if (fetched.canonical_error) {
            return;
        }
        weak_memo.try_emplace(fetched.canonical,
                              Answer<fs::path>{fetched.weak, fetched.weak_error});
        if (fetched.entry_equivalent) {
            equivalent_memo.try_emplace(
                {fetched.canonical, source_plan->packages.at(fetched.candidate.package).entry},
                *fetched.entry_equivalent);
        }
        if (fetched.snapshot_stale && snapshot_hydration) {
            snapshot_hydration->any_stale_on_disk = true;
        }
        if (!fetched.parsed) {
            if (fetched.source) {
                release(*fetched.source); // the worker threw mid-parse
            }
            return;
        }
        if (prefetched.contains(fetched.source->path)) {
            release(*fetched.source); // a second guess of one file (case variant)
            return;
        }
        auto key = fetched.source->path;
        prefetched.emplace(std::move(key),
                           Parsed{std::move(fetched.source), std::move(fetched.module),
                                  fetched.read_stat, fetched.stopped, fetched.from_snapshot,
                                  std::move(fetched.inactive_spans), std::move(fetched.fixups),
                                  fetched.from_snapshot, fetched.candidate.package});
    }
    void release(const Source& source) const {
        if (body_skips) {
            body_skips->forget(source);
        }
    }
    void prefetch() {
        if (sources || partial) {
            return;
        }
        size_t workers = frontend_workers(SIZE_MAX);
        if (workers <= 1) {
            return;
        }
        StageScope scope("load_modules.prefetch");
        (void)std_root(); // its one-time init on this thread, not raced by the workers
        if (source_plan) {
            for (const auto& [id, package] : source_plan->packages) {
                std::error_code error;
                if (!package.entry.empty() && fs::is_regular_file(package.entry, error)) {
                    if (const auto identity = file_identity(package.entry)) {
                        entry_identities.emplace(id, *identity);
                    }
                    if (const auto st = query_file_stat(package.entry)) {
                        entry_stats.emplace(id, *st);
                    }
                }
            }
        }
        static const auto fault = environment_value("CRUX_INTERNAL_PREFETCH_FAULT");
        std::set<fs::path> seen;
        std::set<fs::path> full_wanted;
        std::unordered_map<std::string, std::set<std::string>> symbol_wanted;
        std::set<fs::path> missing_dirs;
        std::vector<Candidate> wave;
        const auto definitely_absent_by_dir = [&](const fs::path& candidate_path) -> bool {
            // Keep long/edge paths and fault-hooked filenames on the direct fs::status path so
            // OS filename errors and CRUX_INTERNAL_PREFETCH_FAULT behave identically.
            if (candidate_path.native().size() >= 240) {
                return false;
            }
            const fs::path file = candidate_path.filename();
            if (file.empty() || file.native().size() >= 200) {
                return false;
            }
            if (fault && file.string() == *fault) {
                return false;
            }
            const fs::path parent = candidate_path.parent_path();
            if (parent.empty()) {
                return false;
            }
            if (missing_dirs.contains(parent)) {
                return true;
            }
            auto [it, fresh] = listings.try_emplace(parent);
            Listing& listing = it->second;
            if (fresh) {
                std::error_code ec;
                fs::directory_iterator dit(parent, ec);
                if (ec) {
                    std::error_code st_ec;
                    const auto st = fs::status(parent, st_ec);
                    if (fs::status_known(st) && !fs::exists(st)) {
                        listings.erase(it);
                        missing_dirs.insert(parent);
                        return true;
                    }
                    listing.failed = true;
                } else {
                    for (const fs::directory_iterator end; !ec && dit != end; dit.increment(ec)) {
                        listing.names.insert(dit->path().filename());
                    }
                    listing.failed = static_cast<bool>(ec);
                }
            }
            return !listing.failed && !listing.names.contains(file);
        };
        const auto enqueue_snapshot_deps = [&](const fs::path& seed_path,
                                               const std::string& package, bool is_std_seed) {
            const StdSnapshot* bundle = nullptr;
            fs::path snap_root;
            if (!resolve_snapshot_bundle(is_std_seed, package, bundle, snap_root) ||
                !within_root(seed_path, snap_root)) {
                return;
            }
            const fs::path rel = seed_path.lexically_relative(snap_root);
            if (rel.empty() || *rel.begin() == "..") {
                return;
            }
            const auto seed_idx = bundle->find_rel_path(rel.generic_string());
            if (!seed_idx) {
                return;
            }
            std::vector<size_t> stack{*seed_idx};
            while (!stack.empty()) {
                const size_t cur = stack.back();
                stack.pop_back();
                for (const auto& dep_mod : bundle->units[cur].dep_modules) {
                    const auto dep_idx = bundle->find_module(dep_mod);
                    if (!dep_idx) {
                        continue;
                    }
                    const fs::path dep_path = snap_root / bundle->units[*dep_idx].rel_path;
                    if (seen.insert(dep_path).second) {
                        wave.push_back({dep_path, package, is_std_seed});
                        stack.push_back(*dep_idx);
                    }
                }
            }
        };
        const auto enqueue_candidate = [&](Candidate cand, bool want_full,
                                           std::string_view wanted_sym) {
            const fs::path cand_path = cand.path;
            const std::string cand_pkg = cand.package;
            const bool cand_std = cand.is_std;
            if (want_full) {
                full_wanted.insert(cand_path);
            } else if (!wanted_sym.empty()) {
                symbol_wanted[cand_path.string()].emplace(wanted_sym);
            }
            if (seen.insert(cand_path).second) {
                wave.push_back(std::move(cand));
                if (want_full) {
                    enqueue_snapshot_deps(cand_path, cand_pkg, cand_std);
                }
            }
        };
        const auto queue_single_import = [&](const Import& import, const std::string& package,
                                             bool filter_exports) {
            if (import.path == Type::string_view_path || import.path == Type::cstr_path ||
                import.path == Type::wstr_path) {
                return;
            }
            std::vector<Candidate> found;
            guess(package, import.path, found);
            for (auto& candidate : found) {
                enqueue_candidate(std::move(candidate), true, {});
            }
            if (const auto dot = import.path.find_last_of('.'); dot != std::string::npos) {
                const std::string parent_mod = import.path.substr(0, dot);
                const std::string sym_name = import.path.substr(dot + 1);
                if (filter_exports && std_snapshot && !std_root().empty() &&
                    (parent_mod == "std" || parent_mod.starts_with("std."))) {
                    if (const auto* route = std_snapshot->find_export_route(parent_mod, sym_name)) {
                        std::vector<Candidate> routed;
                        guess(package, route->target_module, routed);
                        for (auto& candidate : routed) {
                            enqueue_candidate(std::move(candidate), true, {});
                        }
                        return;
                    }
                }
                std::vector<Candidate> parent_cands;
                guess(package, parent_mod, parent_cands);
                for (auto& candidate : parent_cands) {
                    enqueue_candidate(std::move(candidate), !filter_exports,
                                      filter_exports ? std::string_view(sym_name)
                                                     : std::string_view{});
                }
            }
        };
        const auto queue = [&](const Module& module, const std::string& package,
                               bool filter_exports) {
            for (const auto& import : module.imports) {
                queue_single_import(import, package, filter_exports);
            }
        };
        const auto module_declares_symbol = [](const Module& mod, const std::string& sym) -> bool {
            auto has = [&](const auto& decls) {
                return std::ranges::any_of(decls, [&](const auto& d) { return d.name == sym; });
            };
            return has(mod.structures) || has(mod.enumerations) || has(mod.functions) ||
                   has(mod.constants) || has(mod.aliases) || has(mod.interfaces) ||
                   std::ranges::any_of(mod.globals,
                                       [&](const auto& g) { return g.is_static && g.name == sym; });
        };
        queue(program.units[0]->module, program.units[0]->package_id,
              !program.units[0]->shipped_std);
        while (!wave.empty()) {
            poll_cancellation();
            std::vector<Fetched> fetched;
            fetched.reserve(wave.size());
            for (auto& cand : wave) {
                if (definitely_absent_by_dir(cand.path)) {
                    exists_memo.try_emplace(cand.path, Answer<bool>{false, {}});
                    continue;
                }
                fetched.emplace_back();
                fetched.back().candidate = std::move(cand);
            }
            wave.clear();
            if (fetched.empty()) {
                continue;
            }
            // A task that throws (out of memory) leaves its guess unanswered, and run_pool skips
            // the indexes after it: `answered` marks the guesses that really finished, and keep()
            // memoizes only those, so the walk asks the filesystem about the rest.
            if (fetched.size() == 1) {
                try {
                    fetch(fetched[0]);
                    fetched[0].answered = true;
                } catch (...) { // NOLINT(bugprone-empty-catch): leave answered=false so the
                                // walk refetches on the main thread.
                }
            } else {
                (void)run_frontend_pool(std::min(workers, fetched.size()), fetched.size(),
                                        [&](size_t i) {
                                            fetch(fetched[i]);
                                            fetched[i].answered = true;
                                            return true;
                                        });
            }
            for (auto& item : fetched) {
                if (!item.answered) {
                    if (item.source) {
                        release(*item.source); // the worker threw mid-parse
                    }
                    continue;
                }
                if (item.parsed && !item.stopped) {
                    if (full_wanted.contains(item.candidate.path)) {
                        queue(item.module, item.candidate.package, !item.candidate.is_std);
                    } else if (const auto it = symbol_wanted.find(item.candidate.path.string());
                               it != symbol_wanted.end()) {
                        bool need_full = false;
                        for (const auto& sym : it->second) {
                            if (module_declares_symbol(item.module, sym)) {
                                need_full = true;
                                break;
                            }
                        }
                        if (need_full) {
                            full_wanted.insert(item.candidate.path);
                            enqueue_snapshot_deps(item.candidate.path, item.candidate.package,
                                                  item.candidate.is_std);
                            queue(item.module, item.candidate.package, !item.candidate.is_std);
                        } else {
                            for (const auto& sym : it->second) {
                                for (const auto& imp : item.module.imports) {
                                    if (imp.public_symbol && imp.alias == sym) {
                                        queue_single_import(imp, item.candidate.package, true);
                                    }
                                }
                            }
                        }
                    }
                }
                keep(item);
            }
        }
    }
    std::optional<Parsed> take_prefetched(const fs::path& path) {
        const auto found = prefetched.find(path.string());
        if (found == prefetched.end()) {
            return std::nullopt;
        }
        Parsed parsed = std::move(found->second);
        prefetched.erase(found);
        return parsed;
    }
    // The walk's filesystem questions, answered from the memos the prefetch filled.
    bool exists_of(const fs::path& path, std::error_code& error) {
        if (const auto found = exists_memo.find(path); found != exists_memo.end()) {
            error = found->second.error;
            return found->second.value;
        }
        return fs::exists(path, error);
    }
    bool regular_of(const fs::path& path, std::error_code& error) {
        if (const auto found = regular_memo.find(path); found != regular_memo.end()) {
            error = found->second.error;
            return found->second.value;
        }
        return fs::is_regular_file(path, error);
    }
    bool equivalent_of(const fs::path& a, const fs::path& b) {
        if (const auto found = equivalent_memo.find({a, b}); found != equivalent_memo.end()) {
            return found->second;
        }
        return fs::equivalent(a, b); // throws, like before, on failure
    }
    fs::path canonical_of(const fs::path& path, std::error_code& error) {
        if (const auto found = canonical_memo.find(path); found != canonical_memo.end()) {
            error = found->second.error;
            return found->second.value;
        }
        return fs::canonical(path, error);
    }

  public:
    ~Loader() {
        for (const auto& [path, parsed] : prefetched) {
            release(*parsed.source);
        }
    }
    Loader(const Loader&) = delete;
    Loader& operator=(const Loader&) = delete;
    Loader(Loader&&) = delete;
    Loader& operator=(Loader&&) = delete;

  private:
    // Open editor documents take precedence over disk; without a provider only disk is used.
    const std::string* overlay(const fs::path& path) const {
        return sources ? sources->text(path) : nullptr;
    }
    bool within_root(const fs::path& path, const fs::path& allowed_root) const {
        auto r = allowed_root.begin(), p = path.begin();
        for (; r != allowed_root.end(); ++r, ++p) {
            if (p == path.end() || *r != *p) {
                return false;
            }
        }
        return true;
    }
    // L4 (D642, D-C231): the root a unit's `@build::embed` paths must stay inside: its
    // package's root in a project build, the shipped std root for std, else the module root.
    fs::path embed_root(const Unit& unit) const {
        if (unit.shipped_std && !std_root().empty()) {
            return std_root();
        }
        if (source_plan && !unit.package_id.empty()) {
            return source_plan->packages.at(unit.package_id).root;
        }
        return root;
    }
    // A Windows device name (`CON`, `nul.txt`, `COM1`, `LPT¹`, `CONIN$`): opens the device, not
    // a file, in any directory. Refused on every host so a package means the same everywhere.
    static bool device_name(std::string_view component) {
        auto stem = component.substr(0, component.find('.'));
        while (!stem.empty() && stem.back() == ' ') {
            stem.remove_suffix(1);
        }
        std::string upper;
        for (char c : stem) {
            upper += c >= 'a' && c <= 'z' ? static_cast<char>(c - 'a' + 'A') : c;
        }
        static constexpr std::array<std::string_view, 6> fixed = {"CON", "PRN",    "AUX",
                                                                  "NUL", "CONIN$", "CONOUT$"};
        if (std::find(fixed.begin(), fixed.end(), upper) != fixed.end()) {
            return true;
        }
        if (upper.size() < 4 || (!upper.starts_with("COM") && !upper.starts_with("LPT"))) {
            return false;
        }
        const auto digit = std::string_view(upper).substr(3);
        return (digit.size() == 1 && digit[0] >= '0' && digit[0] <= '9') || digit == "\xC2\xB9" ||
               digit == "\xC2\xB2" || digit == "\xC2\xB3";
    }
    // L4: reads every `@build::embed` file of `unit` into its literal (each failure is its own
    // diagnostic). Trust boundary: the written path is untrusted package input. It must be a
    // relative `/` path of plain components (no root, drive, stream or device name); `..` is
    // allowed (`../assets/x` from src/) because the canonical form (every `..`, symlink,
    // junction and reparse point resolved) must lie inside embed_root, which catches every
    // escape; it must be a regular file within embed_size_limit; embed_text checks UTF-8.
    void resolve_embeds(Unit& unit) {
        AstArenaScope arena_scope(ensure_arena(unit.module).get());
        auto& source = *unit.source;
        for (const auto& site : unit.module.embeds) {
            auto& e = *site.node;
            if (!e.embed_pending) {
                continue;
            }
            const bool resolved = recover(source, [&] {
                if (e.literal == Expr::Literal::DirEntries) {
                    embed_dir(unit, e);
                } else {
                    embed_file(unit, e);
                }
            });
            if (!resolved) {
                e.embed_pending = false; // reported; checked on as empty content
                e.text.clear();
                e.args.clear();
            }
        }
    }
    static void validate_embed_path(Source& source, const std::string& spelled,
                                    const std::string& written, Span span) {
        const auto refuse = [&](const std::string& why) {
            source.fail("E0890", spelled + " path '" + written + "' refused: " + why, span);
        };
        if (written.empty()) {
            refuse("the path is empty");
        }
        for (const char c : written) {
            const auto byte = static_cast<unsigned char>(c);
            if (byte < 0x20 || byte == 0x7f) {
                refuse("control character in the path");
            }
            if (c == '\\') {
                refuse("use '/' separators ('\\' is not portable)");
            }
            if (c == ':') {
                refuse("':' (drive, stream or device syntax) is not allowed");
            }
        }
        if (written.front() == '/') {
            refuse("absolute path; embed paths are relative to the source file");
        }
        size_t at = 0;
        while (at <= written.size()) {
            const size_t end = std::min(written.find('/', at), written.size());
            const auto component = std::string_view(written).substr(at, end - at);
            if (component.empty()) {
                refuse("empty path component");
            }
            if (component != "." && component != ".." &&
                (component.back() == '.' || component.back() == ' ')) {
                refuse("a component ends with '.' or a space");
            }
            if (device_name(component)) {
                refuse("'" + std::string(component) + "' is a reserved device name");
            }
            at = end + 1;
        }
    }
    void embed_file(Unit& unit, Expr& e) {
        auto& source = *unit.source;
        const std::string written = e.text;
        const std::string spelled =
            e.literal == Expr::Literal::Bytes ? "@build::embed" : "@build::embed_text";
        const auto refuse = [&](const std::string& why) {
            source.fail("E0890", spelled + " path '" + written + "' refused: " + why, e.span);
        };
        validate_embed_path(source, spelled, written, e.span);
        std::error_code error;
        const auto allowed = fs::canonical(embed_root(unit), error);
        if (error) {
            source.fail("E0891", "cannot resolve the package root for " + spelled, e.span);
        }
        const auto joined = fs::path(source.path).parent_path() /
                            fs::path(std::u8string(reinterpret_cast<const char8_t*>(written.data()),
                                                   written.size()));
        const auto path = fs::canonical(joined, error);
        if (error) {
            // A missing target outside the root is an escape, not "not found": the package root
            // bound holds before existence, so a path cannot probe files outside it.
            std::error_code lexical;
            const auto weak = fs::weakly_canonical(joined, lexical);
            if (!lexical && !within_root(weak, allowed)) {
                refuse("it resolves outside the package root");
            }
            source.fail("E0891", "cannot find file '" + written + "' for " + spelled, e.span);
        }
        note(InputProbe::Canonical, joined, probe_path_bytes(path));
        if (!within_root(path, allowed)) {
            refuse("it resolves outside the package root (symlink or junction escape)");
        }
        const bool regular = fs::is_regular_file(path, error);
        note(InputProbe::Regular, path, regular && !error);
        if (error || !regular) {
            source.fail("E0891", "'" + written + "' is not a regular file (" + spelled + ")",
                        e.span);
        }
        internal_race_hook("CRUX_INTERNAL_EMBED_RACE");
        // HX1.7 (L1346 / L1348, D-C331): the read re-checks the opened handle, so a link
        // swapped in after the checks above is refused, and so is a hard link.
        auto read = read_bounded_confined(path, embed_size_limit(), allowed);
        if (read.status == BoundedRead::Outside) {
            refuse("it resolves outside the package root (a link swapped in after the check)");
        }
        if (read.status == BoundedRead::HardLink) {
            refuse("the file has more than one name (hard link)");
        }
        if (read.status == BoundedRead::TooLarge) {
            source.fail("E0892",
                        "'" + written + "' exceeds the embed limit of " +
                            std::to_string(embed_size_limit()) + " bytes (" + spelled + ")",
                        e.span);
        }
        if (read.status != BoundedRead::Ok) {
            source.fail("E0891", "cannot read '" + written + "' (" + spelled + ")", e.span);
        }
        if (e.literal == Expr::Literal::Text) {
            const auto validation = crux_utf8_validate(
                reinterpret_cast<const unsigned char*>(read.text.data()), read.text.size());
            if (!validation.valid) {
                source.fail("E0894",
                            "'" + written + "' is not valid UTF-8 (byte " +
                                std::to_string(validation.error_offset) +
                                "); use @build::embed for bytes",
                            e.span);
            }
        }
        unit.embedded.push_back({path.string(), read.text});
        e.text = std::move(read.text);
        e.embed_pending = false;
    }
    void embed_dir(Unit& unit, Expr& e) {
        auto& source = *unit.source;
        const std::string written = e.text;
        const std::string spelled = "@build::embed_dir";
        const auto refuse = [&](const std::string& why) {
            source.fail("E0890", spelled + " path '" + written + "' refused: " + why, e.span);
        };
        validate_embed_path(source, spelled, written, e.span);
        std::error_code error;
        const auto allowed = fs::canonical(embed_root(unit), error);
        if (error) {
            source.fail("E0891", "cannot resolve the package root for " + spelled, e.span);
        }
        const auto joined = fs::path(source.path).parent_path() /
                            fs::path(std::u8string(reinterpret_cast<const char8_t*>(written.data()),
                                                   written.size()));
        const auto dir_path = fs::canonical(joined, error);
        if (error) {
            std::error_code lexical;
            const auto weak = fs::weakly_canonical(joined, lexical);
            if (!lexical && !within_root(weak, allowed)) {
                refuse("it resolves outside the package root");
            }
            source.fail("E0891", "cannot find directory '" + written + "' for " + spelled, e.span);
        }
        note(InputProbe::Canonical, joined, probe_path_bytes(dir_path));
        if (!within_root(dir_path, allowed)) {
            refuse("it resolves outside the package root (symlink or junction escape)");
        }
        const bool is_dir = fs::is_directory(dir_path, error);
        note(InputProbe::Directory, dir_path, is_dir && !error);
        if (error || !is_dir) {
            source.fail("E0891", "'" + written + "' is not a directory (" + spelled + ")", e.span);
        }
        struct CollectedEntry {
            std::string rel_path;
            std::string canon_path;
            std::string bytes;
        };
        std::set<std::string> visited_dirs;
        visited_dirs.insert(probe_path_bytes(dir_path));
        std::vector<CollectedEntry> collected;
        size_t total_bytes = 0;
        const size_t max_files = embed_dir_file_limit();
        const size_t max_total = embed_dir_size_limit();
        const size_t max_file = embed_size_limit();
        const auto msg_spelled = [&](const auto&... parts) {
            std::string out;
            (out.append(parts), ...);
            out.append(" (");
            out.append(spelled);
            out.push_back(')');
            return out;
        };
        auto walk = [&](auto& self, const fs::path& cur_dir,
                        const std::string& rel_prefix) -> void {
            note(InputProbe::DirListing, cur_dir, directory_listing_probe(cur_dir));
            std::error_code dir_ec;
            fs::directory_iterator it(cur_dir, dir_ec);
            if (dir_ec) {
                source.fail("E0891", "cannot read directory '" + written + "' (" + spelled + ")",
                            e.span);
            }
            std::vector<std::pair<std::string, fs::path>> children;
            for (; it != fs::directory_iterator(); it.increment(dir_ec)) {
                if (dir_ec) {
                    source.fail("E0891", msg_spelled("cannot read directory '", written, "'"),
                                e.span);
                }
                const auto entry_path = it->path();
                const std::string name = probe_path_bytes(entry_path.filename());
                const auto utf8 = crux_utf8_validate(
                    reinterpret_cast<const unsigned char*>(name.data()), name.size());
                if (!utf8.valid) {
                    refuse("entry filename is not valid UTF-8");
                }
                for (const char c : name) {
                    const auto byte = static_cast<unsigned char>(c);
                    if (byte < 0x20 || byte == 0x7f || c == '/') {
                        refuse("invalid character in entry filename '" + name + "'");
                    }
                }
                children.emplace_back(name, entry_path);
            }
            std::sort(children.begin(), children.end(),
                      [](const auto& a, const auto& b) { return a.first < b.first; });
            for (const auto& [name, entry_path] : children) {
                const std::string rel = rel_prefix + name;
                std::error_code ce;
                const auto canon = fs::canonical(entry_path, ce);
                note(InputProbe::Canonical, entry_path,
                     ce ? std::string("!") : probe_path_bytes(canon));
                if (ce) {
                    source.fail("E0891", msg_spelled("cannot resolve '", rel, "'"), e.span);
                }
                if (!within_root(canon, allowed)) {
                    refuse("'" + rel +
                           "' resolves outside the package root (symlink or junction escape)");
                }
                std::error_code st_ec;
                const bool child_dir = fs::is_directory(canon, st_ec);
                if (!st_ec && child_dir) {
                    const std::string key = probe_path_bytes(canon);
                    if (!visited_dirs.insert(key).second) {
                        refuse("symlink cycle at '" + rel + "'");
                    }
                    self(self, canon, rel + "/");
                    continue;
                }
                const bool child_reg = fs::is_regular_file(canon, st_ec);
                if (st_ec || !child_reg) {
                    source.fail("E0891",
                                msg_spelled("'", rel, "' is not a regular file or directory"),
                                e.span);
                }
                if (collected.size() >= max_files) {
                    source.fail("E0892",
                                msg_spelled("'", written, "' exceeds the embed_dir file limit of ",
                                            std::to_string(max_files), " files"),
                                e.span);
                }
                auto read = read_bounded_confined(canon, max_file, allowed);
                if (read.status == BoundedRead::Outside) {
                    refuse("'" + rel +
                           "' resolves outside the package root (a link swapped in after the "
                           "check)");
                }
                if (read.status == BoundedRead::HardLink) {
                    refuse("'" + rel + "' has more than one name (hard link)");
                }
                if (read.status == BoundedRead::TooLarge) {
                    source.fail("E0892",
                                msg_spelled("'", rel, "' exceeds the embed limit of ",
                                            std::to_string(max_file), " bytes"),
                                e.span);
                }
                if (read.status != BoundedRead::Ok) {
                    source.fail("E0891", msg_spelled("cannot read '", rel, "'"), e.span);
                }
                if (read.text.size() > max_total - total_bytes) {
                    source.fail("E0892",
                                msg_spelled("'", written, "' exceeds the embed_dir limit of ",
                                            std::to_string(max_total), " bytes"),
                                e.span);
                }
                total_bytes += read.text.size();
                collected.push_back({rel, canon.string(), std::move(read.text)});
            }
        };
        walk(walk, dir_path, "");
        std::sort(collected.begin(), collected.end(),
                  [](const auto& a, const auto& b) { return a.rel_path < b.rel_path; });
        e.args.clear();
        e.args.reserve(collected.size() * 2);
        for (auto& item : collected) {
            unit.embedded.push_back({item.canon_path, item.bytes});
            auto path_expr = make_expr();
            path_expr->kind = Expr::Integer;
            path_expr->literal = Expr::Literal::Text;
            path_expr->text = std::move(item.rel_path);
            path_expr->span = e.span;
            auto bytes_expr = make_expr();
            bytes_expr->kind = Expr::Integer;
            bytes_expr->literal = Expr::Literal::Bytes;
            bytes_expr->text = std::move(item.bytes);
            bytes_expr->span = e.span;
            e.args.push_back(std::move(path_expr));
            e.args.push_back(std::move(bytes_expr));
        }
        e.text.clear();
        e.embed_pending = false;
    }
    struct Request {
        std::string package_id, logical_name, key;
        fs::path module_root, path, fallback_path, allowed_root;
        bool package_entry = false;
        bool shipped_std = false;
    };
    Request request(Unit& unit, const Import& import, const std::string& name) {
        Request result;
        result.package_id = unit.package_id;
        result.logical_name = name;
        result.module_root = root;
        if (source_plan) {
            const auto& owner = source_plan->packages.at(unit.package_id);
            result.module_root = owner.source_root;
            const auto dot = name.find('.');
            const auto alias = name.substr(0, dot);
            auto local = name;
            std::replace(local.begin(), local.end(), '.', '/');
            // The LSP workspace entry (partial load) imports every local module by its logical
            // name: a local module spelled like a dependency alias is that local module, not
            // the dependency, or it would never be indexed.
            auto found = owner.dependencies.find(alias);
            // One probe of the local path per import: a second one would log a duplicate
            // inputs_log entry that every reuse check (analysis_session.cpp) answers again.
            std::optional<bool> local_exists;
            const auto local_probe = [&] {
                if (!local_exists) {
                    local_exists = probe(unit, import, result.module_root / (local + ".agni")) ||
                                   probe(unit, import, result.module_root / (local + ".cx"));
                }
                return *local_exists;
            };
            if (found != owner.dependencies.end() && partial && unit.source == &entry &&
                local_probe()) {
                found = owner.dependencies.end();
            }
            if (found != owner.dependencies.end()) {
                if (local_probe() || names.contains(unit.package_id + '.' + name)) {
                    unit.source->fail(
                        "E0113", "dependency alias conflicts with a local module: '" + alias + "'",
                        import.span);
                }
                result.package_id = found->second;
                const auto& target = source_plan->packages.at(result.package_id);
                result.module_root = target.source_root;
                result.package_entry = dot == std::string::npos;
                if (result.package_entry) {
                    result.path = target.entry;
                } else {
                    result.logical_name = name.substr(dot + 1);
                }
            }
        }
        result.key = source_plan ? result.package_id +
                                       (result.package_entry ? "#entry" : "." + result.logical_name)
                                 : name;
        if (!result.package_entry) {
            auto relative = result.logical_name;
            std::replace(relative.begin(), relative.end(), '.', '/');
            result.path = result.module_root / (relative + ".agni");
            result.fallback_path = result.module_root / (relative + ".cx");
        }
        result.allowed_root = result.package_entry
                                  ? source_plan->packages.at(result.package_id).root
                                  : result.module_root;
        // D549 (lead override) + D554: `std` is a reserved root. A `std.*` module always comes from
        // the shipped stdlib/; a local file at that path would shadow it (supply-chain confusion),
        // so it is E0116 instead of a silent override. Inside stdlib/ the two paths coincide.
        if (!result.package_entry && (name == "std" || name.starts_with("std."))) {
            const bool inside_std = !std_root().empty() && within_root(result.path, std_root());
            if (!inside_std &&
                (probe(unit, import, result.path) ||
                 (!result.fallback_path.empty() && probe(unit, import, result.fallback_path)))) {
                unit.source->fail("E0116",
                                  "local module '" + import_spelling(import.path) +
                                      "' is under the reserved root 'std'; the shipped std cannot "
                                      "be shadowed - rename the local module",
                                  import.span);
            }
        }
        if (!result.package_entry && (name == "std" || name.starts_with("std.")) &&
            !std_root().empty()) {
            auto relative = name;
            std::replace(relative.begin(), relative.end(), '.', '/');
            result.module_root = result.allowed_root = std_root();
            result.path = result.module_root / (relative + ".agni");
            result.fallback_path = result.module_root / (relative + ".cx");
            result.logical_name = name;
            result.key = "std#" + name;
            result.shipped_std = true;
        }
        return result;
    }
    // A shipped std file checked as the root unit (`cruxc check stdlib/std/...`, an editor open
    // on stdlib/) has the std privileges its imported copy has (D556 primitive retypes). The
    // canonical path decides, so a user file that only declares `module std.x` gets none;
    // canonicalizing resolves symlinks and, on Windows, the real case of every existing component.
    // The logged probe puts the answer in the inputs log, so a retargeted link or junction
    // invalidates a reused analysis instead of keeping a stale privilege decision.
    bool shipped_std_entry(const std::string& name) {
        if (std_root().empty() || (name != "std" && !name.starts_with("std."))) {
            return false;
        }
        std::error_code error;
        const auto path = weakly_canonical(fs::path(entry.path), error);
        return !error && within_root(path, std_root());
    }
    static const fs::path& std_root() {
        static const fs::path root = [] {
            std::error_code error;
            const fs::path configured{CRUX_STDLIB_DIR};
            auto canonical = fs::weakly_canonical(configured, error);
            return error || !fs::is_directory(canonical, error) ? fs::path{} : canonical;
        }();
        return root;
    }
    // Logged is_regular_file / equivalent (they throw on failure, like the unlogged calls did).
    // An open editor document counts as a regular file even before it is saved.
    bool entry_file(const fs::path& path) {
        bool result = overlay(path) != nullptr;
        if (!result) {
            // P2 b3: one answer per package entry (asked once per load), not one per call.
            if (const auto found = regular_memo.find(path); found != regular_memo.end()) {
                result = found->second.value;
            } else {
                result = fs::is_regular_file(path); // throws, like before, on failure
                regular_memo.emplace(path, Answer<bool>{result, {}});
            }
        }
        note(InputProbe::Regular, path, result);
        return result;
    }
    bool equivalent(const fs::path& a, const fs::path& b) {
        // Unsaved documents have no file identity: compare their resolved paths instead.
        const bool result = sources && !(fs::exists(a) && fs::exists(b))
                                ? fs::weakly_canonical(a) == fs::weakly_canonical(b)
                                : equivalent_of(a, b);
        note(InputProbe::Equivalent, a, result, b);
        return result;
    }
    // Filesystem probes on import-derived paths never throw: a name the host cannot represent
    // (too long, invalid) is a diagnosis at the import, not an internal compiler error.
    [[noreturn]] static void unusable(Unit& unit, const Import& import,
                                      const std::error_code& error) {
        if (error == std::errc::filename_too_long) {
            unit.source->fail("E0002",
                              "module import '" + import_spelling(import.path) +
                                  "' names a path longer than the host allows",
                              import.span);
        }
        unit.source->fail("E0110",
                          "cannot resolve module import '" + import_spelling(import.path) +
                              "': " + error.message(),
                          import.span);
    }
    // P1c 15 (D42): every filesystem answer the program depends on goes to
    // Program::inputs_log, negative ones included, so the no-op fast path can replay it.
    void note(InputProbe::Kind kind, const fs::path& path, std::string result,
              const fs::path& other = {}) {
        program.inputs_log.push_back({kind, probe_path_bytes(path),
                                      other.empty() ? std::string() : probe_path_bytes(other),
                                      std::move(result)});
    }
    void note(InputProbe::Kind kind, const fs::path& path, bool result,
              const fs::path& other = {}) {
        note(kind, path, std::string(result ? "1" : "0"), other);
    }
    static std::optional<Unit::DiskStamp> disk_stamp(const fs::path& path) {
        std::error_code error;
        Unit::DiskStamp stamp;
        stamp.size = fs::file_size(path, error);
        if (!error) {
            stamp.time = fs::last_write_time(path, error);
        }
        return error ? std::nullopt : std::optional{stamp};
    }
    // SO.1 (D-B3): on a case-insensitive filesystem (Windows, macOS default) `std/time/Duration.cx`
    // exists when `std/time/duration.cx` does, so the symbol import `std::time::Duration` would
    // pick the leaf module file. A module file counts only when its name matches exactly.
    // PF1.d (P-010): every OS runs the check; Linux mounts can fold case too (WSL DrvFs `/mnt/c`,
    // ext4 casefold, FAT / exFAT, SMB). It runs only after a probe hit, so misses cost nothing.
    // A parent the process can traverse but not list (Linux `--x` dir) keeps the probe hit:
    // the case check needs the listing, and refusing a file the OS just opened by name would
    // break imports that worked before the check ran on every OS.
    // P2 b2: one listing per directory per load (a package directory of n modules was listed
    // n times); the tree is read once per build, like every other probe here.
    struct Listing {
        std::set<fs::path> names;
        bool failed = false;
    };
    std::map<fs::path, Listing> listings;
    bool exact_case(const fs::path& path) {
        auto [found, fresh] = listings.try_emplace(path.parent_path());
        Listing& listing = found->second;
        if (fresh) {
            std::error_code error;
            fs::directory_iterator it(path.parent_path(), error);
            for (const fs::directory_iterator end; !error && it != end; it.increment(error)) {
                listing.names.insert(it->path().filename());
            }
            listing.failed = static_cast<bool>(error);
        }
        return listing.failed || listing.names.contains(path.filename());
    }
    // Exists + exact case; an unusable path leaves `error` set (nothing logged then).
    bool probe_path(const fs::path& path, std::error_code& error) {
        bool found = overlay(path) || exists_of(path, error);
        if (error) {
            return false;
        }
        if (found && !overlay(path)) {
            found = exact_case(path);
        }
        note(InputProbe::Exists, path, found);
        return found;
    }
    bool probe(Unit& unit, const Import& import, const fs::path& path) {
        std::error_code error;
        const bool found = probe_path(path, error);
        if (error) {
            unusable(unit, import, error);
        }
        return found;
    }
    bool available(Unit& unit, const Import& import, Request& requested) {
        if (names.contains(requested.key)) {
            return true;
        }
        if (!requested.path.empty() && probe(unit, import, requested.path)) {
            return true;
        }
        if (!requested.fallback_path.empty() && probe(unit, import, requested.fallback_path)) {
            requested.path = std::move(requested.fallback_path);
            requested.fallback_path.clear();
            return true;
        }
        return false;
    }
    // Loader::load's file part (shared with the Crux load walk's host, D-P3.60): `path` must
    // be a regular file whose canonical form (written back to `path`) lies within
    // `allowed_root`; it is read within the source size limit, validated, lexed, parsed and
    // target-selected into a new unit (`dependency`). Anything else is the failure it reports
    // (Unusable leaves `error` set). A diagnostic in the loaded file is a Stop; a read failure
    // other than the size or file kind throws runtime_error.
    enum class Opened { Ok, Missing, Unusable, Outside, TooLarge, NotRegular };
    Opened open_unit(fs::path& path, const fs::path& allowed_root, bool shipped_std,
                     const std::string& package_id, size_t& dependency, std::error_code& error) {
        const auto* open = overlay(path);
        bool regular = open != nullptr;
        if (!regular) {
            regular = probe_path(path, error);
            if (error) {
                return Opened::Unusable;
            }
            regular = regular && regular_of(path, error);
        }
        if (!error) {
            note(InputProbe::Regular, path, regular);
        }
        if (!regular) {
            return error ? Opened::Unusable : Opened::Missing;
        }
        const auto requested_path = path;
        // An open document need not exist on disk yet: it resolves lexically.
        path = open && !fs::exists(path, error) ? fs::weakly_canonical(path, error)
                                                : canonical_of(path, error);
        if (error) {
            return Opened::Unusable;
        }
        note(InputProbe::Canonical, requested_path, probe_path_bytes(path));
        if (!within_root(path, allowed_root)) {
            return Opened::Outside;
        }
        // Overlay text gets the same size bound as a disk read.
        if (const auto* resolved = overlay(path)) {
            open = resolved;
        }
        // P2 b3: a file the prefetch parsed is taken as is (the same read, validate, lex and
        // parse ran on a worker); anything else is read and parsed here.
        auto hit = open ? std::nullopt : take_prefetched(path);
        const StdSnapshot* snap_bundle_unused = nullptr;
        fs::path snap_root_unused;
        const bool snapshot_allowed =
            resolve_snapshot_bundle(shipped_std, package_id, snap_bundle_unused, snap_root_unused);
        // Never hydrate a non-`shipped_std` import from `std.cxmod` or unconfigured package.
        if (hit && hit->from_snapshot && !snapshot_allowed) {
            hit.reset();
        }
        // Phase 8A / L4.9: also check `std.cxmod` or `<pkg>.cxpkgmod` directly here (covers `-j
        // 1`).
        if (!hit && !open && snapshot_allowed) {
            auto snap_src = std::make_unique<Source>();
            Module snap_mod;
            std::vector<Span> snap_inactive;
            StdSnapshotUnitFixups snap_fixups;
            FileStatMeta snap_stat{};
            bool snap_stale = false;
            if (try_decode_snapshot_unit(shipped_std, package_id, path, *snap_src, snap_mod,
                                         snap_inactive, snap_fixups, snap_stat, snap_stale)) {
                hit.emplace(Parsed{std::move(snap_src), std::move(snap_mod), snap_stat, false, true,
                                   std::move(snap_inactive), std::move(snap_fixups), true,
                                   package_id});
            } else if (snap_stale && snapshot_hydration) {
                snapshot_hydration->any_stale_on_disk = true;
            }
        }
        ModuleAstLookup cached;
        bool source_cached = false;
        StageScope read_scope("load_modules.read");
        const auto before = !open && sources ? disk_stamp(path) : std::nullopt;
        BoundedRead read{BoundedRead::Ok, {}};
        if (!hit) {
            if (open) {
                read = open->size() > source_size_limit() ? BoundedRead{BoundedRead::TooLarge, {}}
                                                          : BoundedRead{BoundedRead::Ok, *open};
            } else {
                source_cached = daemon_lookup_module_ast(path, source_size_limit(), cached);
                if (source_cached || !cached.source_text.empty()) {
                    read = BoundedRead{BoundedRead::Ok, std::move(cached.source_text)};
                } else {
                    read = read_bounded(path, source_size_limit());
                }
            }
        }
        const auto after = before ? disk_stamp(path) : std::nullopt;
        read_scope.stop();
        if (read.status == BoundedRead::TooLarge) {
            return Opened::TooLarge;
        }
        if (read.status == BoundedRead::NotRegular) {
            return Opened::NotRegular;
        }
        if (read.status != BoundedRead::Ok) {
            throw std::runtime_error("cannot read " + path.string());
        }
        auto loaded = std::make_unique<Unit>();
        loaded->shipped_std = shipped_std;
        loaded->storage =
            hit ? std::move(hit->source)
                : std::make_unique<Source>(Source{path.string(), std::move(read.text), {}});
        if (!hit && source_cached) {
            loaded->storage->line_starts = std::move(cached.line_starts);
            loaded->storage->indexed_size = loaded->storage->text.size();
        }
        loaded->source = loaded->storage.get();
        loaded->read_stat = hit ? hit->read_stat : cached.stat;
        if (before && after && before->size == after->size && before->time == after->time &&
            after->size == loaded->source->text.size()) {
            loaded->disk_stamp = after;
        }
        dependency = program.units.size();
        program.units.push_back(std::move(loaded));
        auto& target = *program.units[dependency];
        progress::advance(&target.source->path);
        if (hit) {
            target.module = std::move(hit->module);
            if (hit->from_snapshot && snapshot_allowed && snapshot_hydration) {
                target.inactive_spans = std::move(hit->inactive_spans);
                target.snapshot_hydrated = true;
                if (snapshot_hydration->unit_fixups.size() <= dependency) {
                    snapshot_hydration->unit_fixups.resize(dependency + 1);
                }
                snapshot_hydration->unit_fixups[dependency] = std::move(hit->fixups);
                return Opened::Ok;
            }
            if (hit->target_selected && hit->selected_package == package_id) {
                target.inactive_spans = std::move(hit->inactive_spans);
                adopt_failures(*target.source);
                if (hit->stopped || !target.source->diagnostics.empty()) {
                    throw Stop{};
                }
                refuse_std_only(target);
                return Opened::Ok;
            }
            adopt_failures(*target.source); // numbered on the worker; renumber in walk order
            if (hit->stopped) {
                throw Stop{};
            }
        } else {
            const bool ast_reused =
                !open && try_reuse_module_ast(path, cached, *target.source, target.module);
            if (!ast_reused) {
                if (!source_cached) {
                    target.source->validate();
                }
                const bool decl_only = decl_only_std && shipped_std;
                std::vector<Span> used_skips;
                lex_and_parse(*target.source, target.module, &used_skips, decl_only);
                if (!decl_only && !open && cached.stat && !daemon_ast_fault_injection_active()) {
                    daemon_store_module_ast(path, *cached.stat, *target.source, used_skips,
                                            target.module);
                }
            }
        }
        if (!target.source->diagnostics.empty()) {
            throw Stop{};
        }
        refuse_std_only(target);
        std::optional<BuildConfig> package_build;
        select_target(*target.source, target.module,
                      program.build.for_package(package_id, package_build), target.inactive_spans);
        return Opened::Ok;
    }
    size_t load(Unit& unit, const Import& import, const Request& requested) {
        if (names.contains(requested.key)) {
            return names.at(requested.key);
        }
        auto path = requested.path;
        if (requested.package_entry && path.empty()) {
            unit.source->fail(
                "E0901",
                "this dependency has no Agni entry module; prepare supported bindings explicitly",
                import.span);
        }
        std::error_code error;
        size_t dependency = 0;
        Opened opened = open_unit(path, requested.allowed_root, requested.shipped_std,
                                  requested.package_id, dependency, error);
        if (opened == Opened::Missing && !requested.fallback_path.empty()) {
            path = requested.fallback_path;
            error.clear();
            opened = open_unit(path, requested.allowed_root, requested.shipped_std,
                               requested.package_id, dependency, error);
        }
        switch (opened) {
        case Opened::Ok:
            break;
        case Opened::Missing:
            unit.source->fail("E0110",
                              "cannot find module or symbol import '" +
                                  import_spelling(import.path) + "' under " +
                                  requested.module_root.string(),
                              import.span);
        case Opened::Unusable:
            unusable(unit, import, error);
        case Opened::Outside:
            unit.source->fail("E0114", "module resolves outside the declared module root",
                              import.span);
        case Opened::TooLarge:
            unit.source->fail("E0002",
                              "imported module '" + import_spelling(import.path) + "' exceeds " +
                                  source_size_limit_text(),
                              import.span);
        case Opened::NotRegular:
            unit.source->fail("E0110",
                              "module import '" + import_spelling(import.path) +
                                  "' does not resolve to a regular file",
                              import.span);
        }
        auto& target = *program.units[dependency];
        const bool hydrated_pkg_unit =
            target.snapshot_hydrated && !target.shipped_std && source_plan;
        if (!requested.package_entry) {
            const std::string expected_name =
                hydrated_pkg_unit ? (requested.package_id + '.' + requested.logical_name)
                                  : requested.logical_name;
            if (target.module.name != expected_name) {
                unit.source->fail("E0112",
                                  "import '" + import_spelling(import.path) +
                                      "' resolved to a file declaring module '" +
                                      import_spelling(target.module.name) + "'",
                                  import.span);
            }
        }
        target.package_id = requested.package_id;
        if (source_plan && !target.shipped_std && !hydrated_pkg_unit) {
            // D782: shipped std keeps its own names (all under `std.`; a user package `std`
            // declaring the same path stops at E0112), so the std paths the compiler names
            // match in package builds too.
            target.module.name = requested.package_id + '.' + target.module.name;
        }
        if (names.contains(target.module.name) && names.at(target.module.name) != dependency) {
            unit.source->fail("E0112", "two source files declare the same package/module identity",
                              import.span);
        }
        names[requested.key] = dependency;
        names[target.module.name] = dependency;
        if (source_plan) {
            const auto& package = source_plan->packages.at(requested.package_id);
            if (!package.entry.empty() && entry_file(package.entry) &&
                equivalent(path, package.entry)) {
                names[requested.package_id + "#entry"] = dependency;
            }
        }
        return dependency;
    }
    Unit::ImportedSymbol symbol(Unit& unit, const Import& import, size_t dependency,
                                const std::string& name) {
        const auto& target = program.units[dependency]->module;
        std::optional<Unit::ImportedSymbol> result;
        auto find = [&](const auto& declarations, Unit::ImportedSymbol::Kind kind) {
            for (const auto& declaration : declarations) {
                if (declaration.name == name) {
                    if (!declaration.public_symbol) {
                        unit.source->fail("E0111",
                                          "imported symbol '" + import_spelling(import.path) +
                                              "' is private; expose it with pub",
                                          import.span);
                    }
                    result = Unit::ImportedSymbol{kind,        dependency,
                                                  name,        declaration.span,
                                                  import.span, import.public_symbol};
                }
            }
        };
        find(target.structures, Unit::ImportedSymbol::Structure);
        find(target.enumerations, Unit::ImportedSymbol::Enumeration);
        find(target.functions, Unit::ImportedSymbol::Function);
        find(target.constants, Unit::ImportedSymbol::Constant);
        find(target.aliases, Unit::ImportedSymbol::Alias);
        find(target.interfaces, Unit::ImportedSymbol::Interface); // D733: `import std::ops::Add;`
        if (result && !unit.shipped_std && target.is_std_only(name)) {
            unit.source->fail("E0111",
                              "imported symbol '" + import_spelling(import.path) +
                                  "' is std-internal (pub(std)); use the public std API",
                              import.span);
        }
        if (result && target.is_pkg_only(name) && !same_package(unit, *program.units[dependency])) {
            unit.source->fail("E0111",
                              "imported symbol '" + import_spelling(import.path) +
                                  "' is package-internal (pub(pkg)) in another package",
                              import.span);
        } else if (result && import.public_symbol && target.is_pkg_only(name)) {
            // A re-export would hand the item to other packages.
            unit.source->fail("E0111",
                              "'" + import_spelling(import.path) +
                                  "' is pub(pkg); a pub import cannot re-export it",
                              import.span);
        }
        if (!result) {
            // HX1.4 (H4.3): `import m::TICKS;` binds a `static` (not an `extern C` global).
            for (const auto& global : target.globals) {
                if (!global.is_static || global.name != name) {
                    continue;
                }
                if (!global.public_symbol) {
                    unit.source->fail("E0111",
                                      "imported symbol '" + import_spelling(import.path) +
                                          "' is private; expose it with pub",
                                      import.span);
                }
                result = Unit::ImportedSymbol{
                    Unit::ImportedSymbol::Static, dependency, name, global.span, import.span,
                    import.public_symbol};
            }
        }
        if (!result) {
            // R5.3d: a `pub import` of the dependency re-exports the defining declaration itself
            // (same unit + name, never a copy); follow() visited the dependency first.
            const auto& bound = program.units[dependency]->imported_symbols;
            if (auto found = bound.find(name); found != bound.end()) {
                if (!found->second.reexported) {
                    unit.source->fail("E0110",
                                      "module '" + target.name + "' imports '" + name +
                                          "' without re-exporting it; only 'pub import' "
                                          "re-exports",
                                      import.span);
                }
                result = found->second;
                result->import_span = import.span;
                result->reexported = import.public_symbol;
            }
        }
        if (!result) {
            unit.source->fail("E0110",
                              "module '" + target.name + "' declares no symbol '" + name +
                                  "'; imports do not re-export other imports",
                              import.span);
        }
        return *result;
    }
    // One module being visited: the names it introduced so far and its next import. The map is
    // boxed so moving a frame (stack growth) cannot throw.
    using Introduced = std::map<std::string, std::pair<Span, std::string>>;
    struct Frame {
        size_t index;
        std::unique_ptr<Introduced> introduced;
        size_t next = 0;
    };
    Frame enter(size_t index) {
        auto& unit = *program.units[index];
        active.insert(index);
        Frame frame{index, std::make_unique<Introduced>(), 0};
        auto declarations = [&](const auto& members) {
            for (const auto& declaration : members) {
                frame.introduced->emplace(
                    declaration.name,
                    std::pair{declaration.span, "declaration '" + declaration.name + "'"});
            }
        };
        declarations(unit.module.functions);
        declarations(unit.module.enumerations);
        declarations(unit.module.structures);
        declarations(unit.module.constants);
        declarations(unit.module.aliases);
        return frame;
    }
    bool build_request_if_valid(const std::string& pkg_id, const std::string& name,
                                Request& result) {
        result = Request{};
        result.package_id = pkg_id;
        result.logical_name = name;
        result.module_root = root;
        if (source_plan) {
            const auto& owner = source_plan->packages.at(pkg_id);
            result.module_root = owner.source_root;
            const auto dot = name.find('.');
            const auto alias = name.substr(0, dot);
            auto local = name;
            std::replace(local.begin(), local.end(), '.', '/');
            if (auto found = owner.dependencies.find(alias); found != owner.dependencies.end()) {
                std::error_code ec;
                if (probe_path(result.module_root / (local + ".agni"), ec) || ec ||
                    probe_path(result.module_root / (local + ".cx"), ec) || ec ||
                    names.contains(pkg_id + '.' + name)) {
                    return false;
                }
                result.package_id = found->second;
                const auto& target = source_plan->packages.at(result.package_id);
                result.module_root = target.source_root;
                result.package_entry = dot == std::string::npos;
                if (result.package_entry) {
                    result.path = target.entry;
                } else {
                    result.logical_name = name.substr(dot + 1);
                }
            }
        }
        result.key = source_plan ? result.package_id +
                                       (result.package_entry ? "#entry" : "." + result.logical_name)
                                 : name;
        if (!result.package_entry) {
            auto relative = result.logical_name;
            std::replace(relative.begin(), relative.end(), '.', '/');
            result.path = result.module_root / (relative + ".agni");
            result.fallback_path = result.module_root / (relative + ".cx");
        }
        result.allowed_root = result.package_entry
                                  ? source_plan->packages.at(result.package_id).root
                                  : result.module_root;
        if (!result.package_entry && (name == "std" || name.starts_with("std."))) {
            const bool inside_std = !std_root().empty() && within_root(result.path, std_root());
            std::error_code ec;
            if (!inside_std &&
                (probe_path(result.path, ec) || ec ||
                 (!result.fallback_path.empty() && (probe_path(result.fallback_path, ec) || ec)))) {
                return false;
            }
            if (!std_root().empty()) {
                auto relative = name;
                std::replace(relative.begin(), relative.end(), '.', '/');
                result.module_root = result.allowed_root = std_root();
                result.path = result.module_root / (relative + ".agni");
                result.fallback_path = result.module_root / (relative + ".cx");
                result.logical_name = name;
                result.key = "std#" + name;
                result.shipped_std = true;
            }
        }
        return true;
    }

    const ExportSummary* peek_export_summary(const Request& req) {
        if (req.package_entry || req.path.empty()) {
            return nullptr;
        }
        const std::string cache_key = req.key + "|" + req.package_id + "|" + req.path.string();
        if (const auto it = export_summary_cache.find(cache_key);
            it != export_summary_cache.end()) {
            return &it->second;
        }
        ExportSummary summary;
        summary.package_id = req.package_id;

        fs::path path = req.path;
        const auto* open = overlay(path);
        bool regular = open != nullptr;
        std::error_code error;
        if (!regular) {
            regular = probe_path(path, error);
            if (!error) {
                regular = regular && regular_of(path, error);
            }
        }
        if (!error) {
            note(InputProbe::Regular, path, regular);
        }
        if (error || !regular) {
            return &export_summary_cache.emplace(cache_key, std::move(summary)).first->second;
        }
        const auto requested_path = path;
        path = open && !fs::exists(path, error) ? fs::weakly_canonical(path, error)
                                                : canonical_of(path, error);
        if (error) {
            return &export_summary_cache.emplace(cache_key, std::move(summary)).first->second;
        }
        note(InputProbe::Canonical, requested_path, probe_path_bytes(path));
        if (!within_root(path, req.allowed_root)) {
            return &export_summary_cache.emplace(cache_key, std::move(summary)).first->second;
        }
        if (const auto* resolved = overlay(path)) {
            open = resolved;
        }
        summary.canonical_path = path;

        const Module* mod_ptr = nullptr;
        const Source* src_ptr = nullptr;
        std::optional<FileStatMeta> stat_meta;
        bool from_overlay = (open != nullptr);
        std::unique_ptr<Source> overlay_src;
        Module overlay_mod;

        if (open) {
            if (open->size() > source_size_limit()) {
                return &export_summary_cache.emplace(cache_key, std::move(summary)).first->second;
            }
            const bool decl_only = decl_only_std && req.shipped_std;
            overlay_src = std::make_unique<Source>(Source{path.string(), *open, {}});
            try {
                overlay_src->validate();
                std::vector<Span> used_skips;
                lex_and_parse(*overlay_src, overlay_mod, &used_skips, decl_only);
            } catch (const Stop&) {
                return &export_summary_cache.emplace(cache_key, std::move(summary)).first->second;
            }
            if (!overlay_src->diagnostics.empty()) {
                return &export_summary_cache.emplace(cache_key, std::move(summary)).first->second;
            }
            std::optional<BuildConfig> package_build;
            std::vector<Span> inactive;
            try {
                select_target(*overlay_src, overlay_mod,
                              program.build.for_package(req.package_id, package_build), inactive);
            } catch (const Stop&) {
                return &export_summary_cache.emplace(cache_key, std::move(summary)).first->second;
            }
            src_ptr = overlay_src.get();
            mod_ptr = &overlay_mod;
        } else {
            const std::string pkey = path.string();
            auto p_it = prefetched.find(pkey);
            if (p_it == prefetched.end()) {
                std::optional<Parsed> fresh;
                const StdSnapshot* dummy_bundle = nullptr;
                fs::path dummy_root;
                if (resolve_snapshot_bundle(req.shipped_std, req.package_id, dummy_bundle,
                                            dummy_root)) {
                    auto snap_src = std::make_unique<Source>();
                    Module snap_mod;
                    std::vector<Span> snap_inactive;
                    StdSnapshotUnitFixups snap_fixups;
                    FileStatMeta snap_stat{};
                    bool snap_stale = false;
                    if (try_decode_snapshot_unit(req.shipped_std, req.package_id, path, *snap_src,
                                                 snap_mod, snap_inactive, snap_fixups, snap_stat,
                                                 snap_stale)) {
                        fresh.emplace(Parsed{std::move(snap_src), std::move(snap_mod), snap_stat,
                                             false, true, std::move(snap_inactive),
                                             std::move(snap_fixups), true, req.package_id});
                    } else if (snap_stale && snapshot_hydration) {
                        snapshot_hydration->any_stale_on_disk = true;
                    }
                }
                if (!fresh) {
                    ModuleAstLookup cached;
                    const bool source_cached =
                        daemon_lookup_module_ast(path, source_size_limit(), cached);
                    BoundedRead read{BoundedRead::Ok, {}};
                    if (source_cached || !cached.source_text.empty()) {
                        read = BoundedRead{BoundedRead::Ok, std::move(cached.source_text)};
                    } else {
                        read = read_bounded(path, source_size_limit());
                    }
                    if (read.status != BoundedRead::Ok) {
                        return &export_summary_cache.emplace(cache_key, std::move(summary))
                                    .first->second;
                    }
                    auto src =
                        std::make_unique<Source>(Source{path.string(), std::move(read.text), {}});
                    if (source_cached) {
                        src->line_starts = std::move(cached.line_starts);
                        src->indexed_size = src->text.size();
                    }
                    Module mod;
                    bool stopped = false;
                    const bool decl_only = decl_only_std && req.shipped_std;
                    try {
                        if (!try_reuse_module_ast(path, cached, *src, mod)) {
                            if (!source_cached) {
                                src->validate();
                            }
                            std::vector<Span> used_skips;
                            lex_and_parse(*src, mod, &used_skips, decl_only);
                            if (!decl_only && cached.stat && !daemon_ast_fault_injection_active()) {
                                daemon_store_module_ast(path, *cached.stat, *src, used_skips, mod);
                            }
                        }
                    } catch (const Stop&) {
                        stopped = true;
                    }
                    fresh.emplace(Parsed{std::move(src),
                                         std::move(mod),
                                         cached.stat,
                                         stopped,
                                         false,
                                         {},
                                         {},
                                         false,
                                         {}});
                }
                p_it = prefetched.emplace(pkey, std::move(*fresh)).first;
            }
            auto& parsed = p_it->second;
            if (parsed.stopped || !parsed.source->diagnostics.empty()) {
                return &export_summary_cache.emplace(cache_key, std::move(summary)).first->second;
            }
            if (!parsed.target_selected || parsed.selected_package != req.package_id) {
                std::optional<BuildConfig> package_build;
                parsed.inactive_spans.clear();
                try {
                    select_target(*parsed.source, parsed.module,
                                  program.build.for_package(req.package_id, package_build),
                                  parsed.inactive_spans);
                } catch (const Stop&) {
                    parsed.stopped = true;
                    return &export_summary_cache.emplace(cache_key, std::move(summary))
                                .first->second;
                }
                parsed.target_selected = true;
                parsed.selected_package = req.package_id;
            }
            src_ptr = parsed.source.get();
            mod_ptr = &parsed.module;
            stat_meta = parsed.read_stat;
        }

        const Module& mod = *mod_ptr;
        if (!req.shipped_std && (mod.declared_std_root.end != 0 || !mod.std_only.empty())) {
            return &export_summary_cache.emplace(cache_key, std::move(summary)).first->second;
        }
        const bool pkg_snap_prefixed = !req.shipped_std && pkg_snapshots &&
                                       pkg_snapshots->contains(req.package_id) &&
                                       mod.name == req.package_id + '.' + req.logical_name;
        if (mod.name != req.logical_name && !pkg_snap_prefixed) {
            return &export_summary_cache.emplace(cache_key, std::move(summary)).first->second;
        }
        summary.module_name = pkg_snap_prefixed ? req.logical_name : mod.name;
        summary.hop_source_bytes = src_ptr->text;
        auto add_decls = [&](const auto& decls) {
            for (const auto& d : decls) {
                summary.own_decls.insert(d.name);
                if (mod.is_pkg_only(d.name)) {
                    summary.pkg_only_decls.insert(d.name);
                }
            }
        };
        add_decls(mod.structures);
        add_decls(mod.enumerations);
        add_decls(mod.functions);
        add_decls(mod.constants);
        add_decls(mod.aliases);
        add_decls(mod.interfaces);
        for (const auto& g : mod.globals) {
            if (g.is_static) {
                summary.own_decls.insert(g.name);
            }
        }
        for (const auto& imp : mod.imports) {
            if (imp.public_symbol) {
                if (!summary.pub_reexports.emplace(imp.alias, imp.path).second) {
                    return &export_summary_cache.emplace(cache_key, std::move(summary))
                                .first->second;
                }
            } else {
                summary.non_pub_imports.insert(imp.alias);
            }
        }
        for (const auto& conf : mod.conformances) {
            summary.pub_reexports.erase(conf.target.name.str());
        }
        if (req.shipped_std && !from_overlay && !std_root().empty() &&
            within_root(path, std_root())) {
            const fs::path rel = path.lexically_relative(std_root());
            if (!rel.empty() && *rel.begin() != "..") {
                FileStatMeta st{};
                if (stat_meta) {
                    st = *stat_meta;
                } else if (auto q = query_file_stat(path)) {
                    st = *q;
                }
                if (st.size == src_ptr->text.size() &&
                    src_ptr->text.size() <= std::numeric_limits<uint32_t>::max()) {
                    Hasher sh;
                    sh.update(src_ptr->text);
                    summary.hop_meta = StdSnapshotExportHop{
                        mod.name,
                        rel.generic_string(),
                        sh.digest(),
                        st,
                        static_cast<uint32_t>(src_ptr->text.size()),
                        std_snapshot_now_ns(),
                    };
                    summary.has_hop_meta = true;
                }
            }
        }
        summary.usable = true;
        return &export_summary_cache.emplace(cache_key, std::move(summary)).first->second;
    }

    void record_bypassed_hop(Unit& importer, const fs::path& canon_path,
                             std::string source_bytes) const {
        const std::string pstr = canon_path.string();
        for (const auto& existing : importer.embedded) {
            if (existing.path == pstr) {
                return;
            }
        }
        importer.embedded.push_back({pstr, std::move(source_bytes)});
    }

    bool resolve_export_route(Unit& importer, const Request& start_req,
                              const std::string& start_sym, Request& out_req,
                              std::string& out_sym) {
        if (importer.shipped_std || start_req.package_entry || names.contains(start_req.key)) {
            return false;
        }
        if (start_req.shipped_std && std_snapshot && !sources && !std_root().empty()) {
            if (const auto* route =
                    std_snapshot->find_export_route(start_req.logical_name, start_sym)) {
                const int64_t now_ns = std_snapshot_now_ns();
                bool hops_fresh = !route->hops.empty();
                std::vector<std::pair<fs::path, std::string>> hop_files;
                for (const auto& hop : route->hops) {
                    const fs::path hop_path = std_root() / fs::path(hop.rel_path);
                    if (overlay(hop_path)) {
                        hops_fresh = false;
                        break;
                    }
                    FileStatMeta out_stat{};
                    if (!verify_std_snapshot_file_fresh(hop.source_blake3, hop.stat,
                                                        hop.source_size, hop.stored_at_ns, hop_path,
                                                        now_ns, out_stat)) {
                        hops_fresh = false;
                        break;
                    }
                    std::error_code ec;
                    const fs::path canon = canonical_of(hop_path, ec);
                    if (ec || !within_root(canon, std_root())) {
                        hops_fresh = false;
                        break;
                    }
                    const auto read = read_bounded(canon, source_size_limit());
                    if (read.status != BoundedRead::Ok) {
                        hops_fresh = false;
                        break;
                    }
                    note(InputProbe::Regular, hop_path, true);
                    note(InputProbe::Canonical, hop_path, probe_path_bytes(canon));
                    hop_files.emplace_back(canon, read.text);
                }
                if (hops_fresh) {
                    Request target_req;
                    if (build_request_if_valid(importer.package_id, route->target_module,
                                               target_req) &&
                        target_req.shipped_std) {
                        for (auto& [canon, bytes] : hop_files) {
                            record_bypassed_hop(importer, canon, std::move(bytes));
                        }
                        out_req = std::move(target_req);
                        out_sym = route->target_symbol;
                        discovered_export_routes.insert_or_assign(
                            {route->from_module, route->symbol_name}, *route);
                        return true;
                    }
                } else if (snapshot_hydration) {
                    snapshot_hydration->any_stale_on_disk = true;
                }
            }
        }

        struct HopStep {
            std::string from_module;
            std::string sym_name;
            fs::path canon_path;
            std::string hop_source_bytes;
            StdSnapshotExportHop hop_meta;
            bool has_hop_meta = false;
        };
        std::vector<HopStep> trace;
        std::unordered_set<std::string> visited;
        Request cur_req = start_req;
        std::string cur_sym = start_sym;
        for (size_t depth = 0; depth < std_snapshot_max_export_hops; ++depth) {
            const std::string visit_key = cur_req.key + '\x1f' + cur_sym;
            if (!visited.insert(visit_key).second) {
                return false;
            }
            if (depth > 0 && names.contains(cur_req.key)) {
                const size_t loaded_dep = names.at(cur_req.key);
                if (active.contains(loaded_dep)) {
                    return false;
                }
                const Unit& loaded_unit = *program.units[loaded_dep];
                if (loaded_unit.module.is_pkg_only(cur_sym)) {
                    return false;
                }
                auto has_decl = [&](const auto& decls) {
                    return std::ranges::any_of(decls,
                                               [&](const auto& d) { return d.name == cur_sym; });
                };
                const auto& m = loaded_unit.module;
                const bool declared = has_decl(m.structures) || has_decl(m.enumerations) ||
                                      has_decl(m.functions) || has_decl(m.constants) ||
                                      has_decl(m.aliases) || has_decl(m.interfaces) ||
                                      std::ranges::any_of(m.globals, [&](const auto& g) {
                                          return g.is_static && g.name == cur_sym;
                                      });
                if (!declared) {
                    return false;
                }
                for (const auto& step : trace) {
                    record_bypassed_hop(importer, step.canon_path, step.hop_source_bytes);
                }
                out_req = std::move(cur_req);
                out_sym = std::move(cur_sym);
                return true;
            }
            const ExportSummary* sum = peek_export_summary(cur_req);
            if (!sum || !sum->usable) {
                return false;
            }
            if (sum->own_decls.contains(cur_sym)) {
                if (depth == 0 || sum->pkg_only_decls.contains(cur_sym)) {
                    return false;
                }
                if (cur_req.shipped_std && !trace.empty() &&
                    std::ranges::all_of(trace, [](const HopStep& s) { return s.has_hop_meta; })) {
                    for (size_t i = 0; i < trace.size(); ++i) {
                        StdSnapshotExportRoute route;
                        route.from_module = trace[i].from_module;
                        route.symbol_name = trace[i].sym_name;
                        route.target_module = sum->module_name;
                        route.target_symbol = cur_sym;
                        for (size_t j = i; j < trace.size(); ++j) {
                            route.hops.push_back(trace[j].hop_meta);
                        }
                        discovered_export_routes.insert_or_assign(
                            {route.from_module, route.symbol_name}, std::move(route));
                    }
                }
                for (const auto& step : trace) {
                    record_bypassed_hop(importer, step.canon_path, step.hop_source_bytes);
                }
                out_req = std::move(cur_req);
                out_sym = std::move(cur_sym);
                return true;
            }
            if (sum->non_pub_imports.contains(cur_sym)) {
                return false;
            }
            const auto re_it = sum->pub_reexports.find(cur_sym);
            if (re_it == sum->pub_reexports.end()) {
                return false;
            }
            const std::string& next_import_path = re_it->second;
            if (next_import_path == Type::string_view_path || next_import_path == Type::cstr_path ||
                next_import_path == Type::wstr_path) {
                return false;
            }
            Request whole_mod_check;
            if (!build_request_if_valid(sum->package_id, next_import_path, whole_mod_check)) {
                return false;
            }
            std::error_code ec;
            if (names.contains(whole_mod_check.key) ||
                (!whole_mod_check.path.empty() && probe_path(whole_mod_check.path, ec)) || ec) {
                // `pub import whole_module;` is invalid (E0110 module_reexport): fall back so the
                // normal loader emits that diagnostic from `cur_req`.
                return false;
            }
            const size_t dot = next_import_path.find_last_of('.');
            if (dot == std::string::npos) {
                return false;
            }
            Request next_req;
            if (!build_request_if_valid(sum->package_id, next_import_path.substr(0, dot),
                                        next_req)) {
                return false;
            }
            trace.push_back({sum->module_name, cur_sym, sum->canonical_path, sum->hop_source_bytes,
                             sum->hop_meta, sum->has_hop_meta});
            cur_req = std::move(next_req);
            cur_sym = next_import_path.substr(dot + 1);
        }
        return false;
    }

    // Depth-first over the import graph with an explicit stack, not native recursion: an import
    // chain may be as long as the program, so its length is not limited.
    // One import of `unit`: resolve, load and record it, then queue the dependency's visit.
    // Returns true when the import must be retried once the dependency's visit completes (a
    // symbol the dependency only re-exports through `pub import`, R5.3d).
    bool follow(Unit& unit, const Import& import, Introduced& introduced,
                std::vector<Frame>& stack) {
        if (auto previous = introduced.find(import.alias); previous != introduced.end()) {
            Diagnostic diagnostic{"E0101",
                                  "import '" + import_spelling(import.path) +
                                      "' introduces conflicting name '" + import.alias +
                                      "'; use 'as Alias' or a qualified name",
                                  import.span, unit.source->locate(import.span)};
            diagnostic.related.push_back({unit.source->locate(previous->second.first),
                                          "conflicts with " + previous->second.second});
            unit.source->fail(std::move(diagnostic));
        }
        introduced.emplace(import.alias,
                           std::pair{import.span, "import '" + import_spelling(import.path) + "'"});
        if (import.path == Type::string_view_path) {
            // D780: `std::string::StringView` names the lang item in the leaf (auto-loaded by
            // the name), without loading std::string itself.
            unit.builtin_types[import.alias] = LangItem::StringView;
            return false;
        }
        if (import.path == Type::cstr_path || import.path == Type::wstr_path) {
            // SA.5 (D785): `std::ffi::CStr` / `WStr` name the lang items in the leaf
            // std::ffi::cstr (auto-loaded by the name), without loading std::ffi itself.
            unit.builtin_types[import.alias] =
                import.path == Type::cstr_path ? LangItem::CStr : LangItem::WStr;
            return false;
        }
        auto selected = request(unit, import, import.path);
        std::string member;
        if (!selected.package_entry && !available(unit, import, selected)) {
            const auto dot = import.path.find_last_of('.');
            if (dot != std::string::npos) {
                auto parent = request(unit, import, import.path.substr(0, dot));
                if (available(unit, import, parent) || parent.package_entry) {
                    member = import.path.substr(dot + 1);
                    selected = std::move(parent);
                }
            }
        }
        if (!member.empty()) {
            Request routed_req;
            std::string routed_sym;
            if (resolve_export_route(unit, selected, member, routed_req, routed_sym)) {
                const size_t dependency = load(unit, import, routed_req);
                if (active.contains(dependency)) {
                    unit.source->fail("E0901",
                                      "cyclic module imports are not implemented: '" +
                                          import_spelling(import.path) + "'",
                                      import.span);
                }
                auto imported = symbol(unit, import, dependency, routed_sym);
                unit.imported_symbols.emplace(import.alias, imported);
                unit.symbol_paths.emplace(import.path, std::move(imported));
                if (!complete.contains(dependency)) {
                    stack.push_back(enter(dependency));
                }
                return false;
            }
        }
        const size_t dependency = load(unit, import, selected);
        if (active.contains(dependency)) {
            unit.source->fail("E0901",
                              "cyclic module imports are not implemented: '" +
                                  import_spelling(import.path) + "'",
                              import.span);
        }
        if (member.empty() && import.public_symbol) {
            const auto path = import_spelling(import.path);
            diagnostic_rules::fail(
                *unit.source, diagnostic_rules::module_reexport, import.span,
                "re-exporting module '" + path +
                    "' is not implemented; re-export its items with "
                    "'pub import path::Item;'",
                "reexport-module",
                "Re-export each public item by name, for example `pub import " + path +
                    "::Item;`. Use `Item` directly in place of the module-qualified name.",
                path, {{"declaration", import.span, "this public import names a whole module"}});
        }
        if (!member.empty() && !complete.contains(dependency)) {
            const auto& imports = program.units[dependency]->module.imports;
            if (std::any_of(imports.begin(), imports.end(),
                            [&](const Import& candidate) { return candidate.alias == member; })) {
                // The dependency binds `member` by an import: resolve its imports first.
                introduced.erase(import.alias);
                stack.push_back(enter(dependency));
                return true;
            }
        }
        if (member.empty()) {
            unit.imports[import.alias] = dependency;
            if (auto existing = unit.import_paths.find(import.path);
                existing != unit.import_paths.end() && existing->second != dependency) {
                unit.source->fail("E0112", "one imported module path selects two identities",
                                  import.span);
            }
            unit.import_paths[import.path] = dependency;
        } else {
            auto imported = symbol(unit, import, dependency, member);
            unit.imported_symbols.emplace(import.alias, imported);
            unit.symbol_paths.emplace(import.path, std::move(imported));
        }
        if (!complete.contains(dependency)) {
            stack.push_back(enter(dependency));
        }
        return false;
    }
    // A failed import leaves only its diagnostic (D201): the unit it loaded and the names
    // resolving to it go, so later imports of that module load it afresh.
    // An import that failed on a conflicting name never set it: the earlier import keeps it
    // (D223 first stays).
    void forget(Unit& unit, const Import& import, size_t loaded, bool alias_taken) {
        if (!alias_taken) {
            unit.imports.erase(import.alias);
        }
        std::erase_if(names, [&](const auto& entry) { return entry.second >= loaded; });
        program.units.erase(program.units.begin() + static_cast<ptrdiff_t>(loaded),
                            program.units.end());
        if (snapshot_hydration && snapshot_hydration->unit_fixups.size() > program.units.size()) {
            snapshot_hydration->unit_fixups.resize(program.units.size());
        }
    }
    void visit(size_t root_index) {
        if (complete.contains(root_index)) {
            return;
        }
        std::vector<Frame> stack;
        stack.push_back(enter(root_index));
        while (!stack.empty()) {
            poll_cancellation(); // each module step (D212)
            auto& frame = stack.back();
            auto& unit = *program.units[frame.index];
            if (frame.next == unit.module.imports.size()) {
                resolve_embeds(unit);
                active.erase(frame.index);
                complete.insert(frame.index);
                program.order.push_back(frame.index);
                stack.pop_back();
                continue;
            }
            const auto& import = unit.module.imports[frame.next++];
            // One recovery per import (D201); `frame` may move when follow() queues a visit.
            const size_t loaded = program.units.size();
            const bool alias_taken = unit.imports.contains(import.alias);
            const size_t frame_index = stack.size() - 1;
            bool followed = false, deferred = false;
            try {
                followed = recover(*unit.source, [&] {
                    deferred = follow(unit, import, *frame.introduced, stack);
                });
            } catch (const Stop&) {
                if (!partial) {
                    throw;
                }
            }
            if (!followed) {
                forget(unit, import, loaded, alias_taken);
            } else if (deferred) {
                --stack[frame_index].next; // retried after the dependency's visit
            }
        }
    }

  public:
    void skip_bodies(const BodySkips* skips) {
        body_skips = skips;
    }
    void set_decl_only_std(bool enabled) {
        decl_only_std = enabled;
    }
    void use_std_snapshot(const StdSnapshot* snap) {
        std_snapshot = snap;
        if (snap && !snapshot_hydration) {
            snapshot_now_ns = std_snapshot_now_ns();
            snapshot_hydration = std::make_shared<StdSnapshotHydration>();
        }
    }
    void use_pkg_snapshots(const std::unordered_map<std::string, const PackageSnapshot*>* snaps,
                           const std::unordered_map<std::string, fs::path>* roots,
                           std::string_view label_override) {
        pkg_snapshots = snaps;
        pkg_roots = roots;
        root_pkg_label_override = std::string(label_override);
        if (snaps && !snaps->empty() && !snapshot_hydration) {
            snapshot_now_ns = std_snapshot_now_ns();
            snapshot_hydration = std::make_shared<StdSnapshotHydration>();
        }
    }
    Loader(Source& entry, Module module, const fs::path& root, const SourcePlan* plan,
           const BuildConfig& build, const SourceProvider* provider = nullptr)
        : entry(entry), root(fs::canonical(root)), source_plan(plan), sources(provider) {
        program.build = build;
        program.target = build.target;
        note(InputProbe::Canonical, root, probe_path_bytes(this->root));
        auto unit = std::make_unique<Unit>();
        unit->source = &entry;
        unit->module = std::move(module);
        std::optional<BuildConfig> package_build;
        select_target(entry, unit->module,
                      program.build.for_package(plan ? plan->entry_package : std::string_view{},
                                                package_build),
                      unit->inactive_spans);
        unit->shipped_std = shipped_std_entry(unit->module.name);
        refuse_std_only(*unit);
        if (source_plan) {
            const auto& package = source_plan->packages.at(source_plan->entry_package);
            if (package.entry.empty() || !entry_file(package.entry) ||
                !equivalent(package.entry, fs::path(entry.path))) {
                entry.fail("E0005",
                           "source input does not match the explicitly resolved entry package",
                           {0, 0});
            }
            unit->package_id = source_plan->entry_package;
            unit->module.name = unit->package_id + '.' + unit->module.name;
            names[unit->package_id + "#entry"] = 0;
        }
        names[unit->module.name] = 0;
        program.units.push_back(std::move(unit));
    }
    // The path panics print for `unit`: relative to its module root with `/` separators, so a
    // binary does not embed the build machine's directories. Units of another package are
    // `<package label>/<path>` (name, name@version or identity). A source outside its root (a
    // package entry file) keeps its name.
    fs::path weakly_canonical(const fs::path& path, std::error_code& error) {
        fs::path result;
        if (const auto found = weak_memo.find(path); found != weak_memo.end()) {
            result = found->second.value;
            error = found->second.error;
        } else {
            result = fs::weakly_canonical(path, error);
            weak_memo.emplace(path, Answer<fs::path>{result, error}); // package roots repeat
        }
        note(InputProbe::WeaklyCanonical, path,
             error ? std::string("!") : probe_path_bytes(result));
        return result;
    }
    std::string runtime_path(const Unit& unit) {
        fs::path base = root;
        std::string prefix;
        if (source_plan) {
            base = source_plan->packages.at(unit.package_id).source_root;
            if (unit.package_id != source_plan->entry_package) {
                prefix = source_plan->packages.at(unit.package_id).label + '/';
            } else if (!root_pkg_label_override.empty()) {
                prefix = root_pkg_label_override + '/';
            }
        } else if (!root_pkg_label_override.empty()) {
            prefix = root_pkg_label_override + '/';
        }
        std::error_code error;
        const auto path = weakly_canonical(fs::path(unit.source->path), error);
        fs::path relative;
        if (!error) {
            relative = path.lexically_relative(weakly_canonical(base, error));
        }
        if (error || relative.empty() || *relative.begin() == "..") {
            relative = fs::path(unit.source->path).filename();
        }
        return prefix + relative.generic_string();
    }
    // Every unit's diagnostics, once, in report order (D202). Loaded units start empty.
    void merge(size_t entry_start) {
        std::vector<std::pair<const Source*, size_t>> loaded;
        loaded.reserve(program.units.size());
        for (const auto& unit : program.units) {
            loaded.emplace_back(unit->source, 0);
        }
        merge_diagnostics(entry, entry_start, loaded);
    }
    // D779 hint: an open file of an unloaded sealed-method module answers before the disk
    // file (no load). Captured on every exit, a partial load (Stop) included.
    void capture_std_overlays() {
        if (std_root().empty()) {
            return;
        }
        for (const auto module : sealed_method_modules) {
            if (std::ranges::any_of(
                    program.units, [&](const auto& unit) { return unit->module.name == module; })) {
                continue;
            }
            std::string relative(module);
            std::replace(relative.begin(), relative.end(), '.', '/');
            if (const auto* text = overlay(std_root() / (relative + ".agni"))) {
                program.std_overlays.emplace(module, *text);
            } else if (const auto* cx_text = overlay(std_root() / (relative + ".cx"))) {
                program.std_overlays.emplace(module, *cx_text);
            }
        }
    }
    // `partial`: return what loaded even after errors (load_program_partial).
    Program run(bool keep_partial = false) {
        partial = keep_partial;
        const size_t entry_start = entry.diagnostics.size();
        // Total unknown until the walk ends; the entry unit is loaded already.
        const progress::Scope stage(progress::Stage::load, 0);
        progress::reset_counts(0, program.units.size());
        try {
            prefetch();
            visit(0);
            for (auto& unit : program.units) {
                unit->runtime_path = runtime_path(*unit);
            }
            capture_std_overlays();
        } catch (const Stop&) {
            capture_std_overlays();
            merge(entry_start);
            if (partial) {
                return std::move(program);
            }
            throw;
        }
        merge(entry_start);
        if (!partial && entry.diagnostics.size() > entry_start) {
            throw Stop{};
        }
        if (!discovered_export_routes.empty()) {
            if (!snapshot_hydration) {
                snapshot_hydration = std::make_shared<StdSnapshotHydration>();
            }
            for (auto& [_, route] : discovered_export_routes) {
                snapshot_hydration->export_routes.push_back(std::move(route));
            }
        }
        if (snapshot_hydration) {
            snapshot_hydration->unit_fixups.resize(program.units.size());
            program.snapshot_hydration = std::move(snapshot_hydration);
        }
        return std::move(program);
    }
};
Program run_loader(Source& entry, Module module, const fs::path& root,
                   const SourcePlan* source_plan, const BuildConfig& build, const BodySkips* skips,
                   const StdSnapshot* std_snapshot = nullptr, bool decl_only_std = false) {
    Loader loader(entry, std::move(module), root, source_plan, build);
    loader.skip_bodies(skips);
    loader.use_std_snapshot(std_snapshot);
    loader.set_decl_only_std(decl_only_std);
    return loader.run();
}
} // namespace
Program load_program(Source& entry, Module module, const fs::path& root,
                     const SourcePlan* source_plan, const TargetDescription& target) {
    return run_loader(entry, std::move(module), root, source_plan, BuildConfig{&target}, nullptr);
}
Program load_program(Source& entry, Module module, const fs::path& root,
                     const SourcePlan* source_plan, const BuildConfig& build) {
    return run_loader(entry, std::move(module), root, source_plan, build, nullptr);
}
Program load_program(Source& entry, Module module, const fs::path& root,
                     const SourcePlan* source_plan, const BuildConfig& build,
                     const BodySkips* skips, const StdSnapshot* std_snapshot, bool decl_only_std) {
    return run_loader(entry, std::move(module), root, source_plan, build, skips, std_snapshot,
                      decl_only_std);
}
Program load_program_with_pkg_snapshots(
    Source& entry, Module module, const fs::path& root, const SourcePlan* source_plan,
    const BuildConfig& build, const BodySkips* skips, const StdSnapshot* std_snapshot,
    const std::unordered_map<std::string, const PackageSnapshot*>* pkg_snapshots,
    const std::unordered_map<std::string, fs::path>* pkg_roots, bool decl_only_std,
    std::string_view root_pkg_label_override) {
    Loader loader(entry, std::move(module), root, source_plan, build);
    loader.skip_bodies(skips);
    loader.use_std_snapshot(std_snapshot);
    loader.use_pkg_snapshots(pkg_snapshots, pkg_roots, root_pkg_label_override);
    loader.set_decl_only_std(decl_only_std);
    return loader.run();
}
Program load_program_decl_only_std(Source& entry, Module module, const fs::path& root,
                                   const SourcePlan* source_plan, const BuildConfig& build,
                                   const BodySkips* skips, const StdSnapshot* std_snapshot) {
    return run_loader(entry, std::move(module), root, source_plan, build, skips, std_snapshot,
                      true);
}
Program load_program(Source& entry, Module module, const fs::path& root,
                     const SourcePlan* source_plan, const TargetDescription& target,
                     const SourceProvider& sources) {
    return Loader(entry, std::move(module), root, source_plan, BuildConfig{&target}, &sources)
        .run();
}
Program load_program(Source& entry, Module module, const fs::path& root,
                     const SourcePlan* source_plan, const BuildConfig& build,
                     const SourceProvider& sources) {
    return Loader(entry, std::move(module), root, source_plan, build, &sources).run();
}
Program load_program_partial(Source& entry, Module module, const fs::path& root,
                             const SourcePlan* source_plan, const TargetDescription& target,
                             const SourceProvider& sources) {
    return Loader(entry, std::move(module), root, source_plan, BuildConfig{&target}, &sources)
        .run(true);
}
Program load_program_partial(Source& entry, Module module, const fs::path& root,
                             const SourcePlan* source_plan, const BuildConfig& build,
                             const SourceProvider& sources) {
    return Loader(entry, std::move(module), root, source_plan, build, &sources).run(true);
}

std::string shipped_std_text(std::string_view relative) {
    const auto read = read_bounded(fs::path(CRUX_STDLIB_DIR) / fs::path(relative), 1U << 20U);
    return read.status == BoundedRead::Ok ? read.text : std::string{};
}

namespace {
void collect_annotation_library_names(const BuiltinAnnotation& a,
                                      std::vector<std::string_view>& out) {
    if (a.text) {
        out.push_back(*a.text);
    }
    for (const auto& extra : a.more_texts) {
        out.push_back(extra);
    }
}

void append_unique(std::vector<std::string>& out, std::string_view value) {
    if (std::find(out.begin(), out.end(), value) == out.end()) {
        out.emplace_back(value);
    }
}

void append_fixture_vendor_links(std::string_view fixture, std::string_view module,
                                 std::vector<std::string>& libs) {
    std::string_view rest = fixture;
    while (!rest.empty()) {
        const auto end = rest.find(';');
        const auto entry = rest.substr(0, end);
        rest = end == std::string_view::npos ? std::string_view{} : rest.substr(end + 1);
        const auto equals = entry.find('=');
        if (equals == std::string_view::npos || entry.substr(0, equals) != module) {
            continue;
        }
        auto names = entry.substr(equals + 1);
        while (!names.empty()) {
            const auto comma = names.find(',');
            if (const auto name = names.substr(0, comma); !name.empty()) {
                append_unique(libs, name);
            }
            names = comma == std::string_view::npos ? std::string_view{} : names.substr(comma + 1);
        }
    }
}
} // namespace

bool valid_declared_link_library(std::string_view name) {
    if (name.empty() || name.size() > max_link_library_name || name.front() == '-' ||
        name.front() == '.' || name.back() == '.' || name.find("..") != std::string_view::npos) {
        return false;
    }
    for (const char c : name) {
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                        (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.';
        if (!ok) {
            return false;
        }
    }
    return true;
}

void validate_declared_link_libraries(const Program& program) {
    Source* root_source = program.units.empty() ? nullptr : program.units[0]->source;
    auto fail_at = [&](const Unit& unit, std::string message, Span span) -> void {
        try {
            unit.source->fail("E0801", std::move(message), span);
        } catch (const Stop&) {
            if (root_source && unit.source != root_source && !unit.source->diagnostics.empty()) {
                root_source->diagnostics.push_back(unit.source->diagnostics.back());
            }
            throw;
        }
    };
    std::set<std::string, std::less<>> program_libs;
    std::vector<std::string_view> names;
    auto check_annotations = [&](const Unit& unit, const std::vector<BuiltinAnnotation>& anns,
                                 bool allow_extern, std::set<std::string, std::less<>>& mod_libs) {
        std::optional<Span> vendor_span;
        bool has_library = false;
        for (const auto& a : anns) {
            if (a.space == "link" && a.name == "vendor") {
                if (!allow_extern) {
                    fail_at(unit,
                            "'@link::vendor' attaches only to an 'extern' function or 'extern' "
                            "variable",
                            a.span);
                }
                vendor_span = a.span;
                continue;
            }
            if (a.space != "link" || a.name != "library") {
                continue;
            }
            has_library = true;
            if (!allow_extern) {
                fail_at(
                    unit,
                    "'@link::library' attaches only to an 'extern' function or 'extern' variable",
                    a.span);
            }
            names.clear();
            collect_annotation_library_names(a, names);
            if (names.size() > max_link_libraries) {
                fail_at(unit,
                        "'@link::library' lists more than " + std::to_string(max_link_libraries) +
                            " libraries",
                        a.span);
            }
            for (const auto name : names) {
                if (!valid_declared_link_library(name)) {
                    fail_at(unit,
                            "invalid library name '" + std::string(name) +
                                "' in '@link::library': use 1.." +
                                std::to_string(max_link_library_name) +
                                " ASCII alphanumeric, '_', '-', or '.' characters (no leading '-' "
                                "or '.', no trailing '.', no '..')",
                            a.span);
                }
                mod_libs.emplace(name);
                if (mod_libs.size() > max_link_libraries) {
                    fail_at(unit,
                            "module exceeds maximum of " + std::to_string(max_link_libraries) +
                                " distinct '@link::library' libraries",
                            a.span);
                }
                program_libs.emplace(name);
                if (program_libs.size() > max_link_libraries) {
                    fail_at(unit,
                            "program exceeds maximum of " + std::to_string(max_link_libraries) +
                                " distinct '@link::library' libraries",
                            a.span);
                }
            }
        }
        if (vendor_span && !has_library) {
            fail_at(unit, "'@link::vendor' requires '@link::library(...)' on the same declaration",
                    *vendor_span);
        }
    };
    for (const auto& unit : program.units) {
        std::set<std::string, std::less<>> mod_libs;
        for (const auto& f : unit->module.functions) {
            check_annotations(*unit, f.annotations, f.c_abi == Function::CAbi::Extern && !f.builtin,
                              mod_libs);
        }
        for (const auto& g : unit->module.globals) {
            check_annotations(*unit, g.annotations, g.c_extern, mod_libs);
        }
    }
}

ProgramLinkDemands collect_program_link_demands(const Program& program, const Partition& cgus,
                                                fs::path (*resolve_vendor_root)()) {
    ProgramLinkDemands out;
    std::optional<fs::path> resolved_vendor_dir;
    auto vendor_dir = [&]() -> const fs::path& {
        if (!resolved_vendor_dir) {
            resolved_vendor_dir = resolve_vendor_root ? resolve_vendor_root() : fs::path{};
        }
        return *resolved_vendor_dir;
    };
    auto record_from_annotations = [&](size_t unit_idx,
                                       const std::vector<BuiltinAnnotation>& anns) {
        if (unit_idx >= program.units.size()) {
            return;
        }
        bool marked_vendor = false;
        for (const auto& a : anns) {
            if (a.space == "link" && a.name == "vendor") {
                marked_vendor = true;
                break;
            }
        }
        std::vector<std::string_view> names;
        for (const auto& a : anns) {
            if (a.space != "link" || a.name != "library") {
                continue;
            }
            names.clear();
            collect_annotation_library_names(a, names);
            for (const auto name : names) {
                if (!valid_declared_link_library(name)) {
                    continue;
                }
                bool is_vendor = marked_vendor;
                if (!is_vendor) {
                    std::error_code ec;
                    const auto& vdir = vendor_dir();
                    is_vendor = !vdir.empty() && fs::is_regular_file(vdir / name / "DEPS", ec);
                }
                if (is_vendor) {
                    append_unique(out.vendor_needed, name);
                } else {
                    append_unique(out.system_links, name);
                }
            }
        }
    };
    for (const auto& [unit_idx, fn] : cgus.reached_extern_functions) {
        if (fn) {
            record_from_annotations(unit_idx, fn->annotations);
        }
    }
    for (const auto& [unit_idx, gl] : cgus.reached_extern_globals) {
        if (gl) {
            record_from_annotations(unit_idx, gl->annotations);
        }
    }
    if (const auto fixture = environment_value("CRUX_INTERNAL_VENDOR_LINKS");
        fixture && !fixture->empty()) {
        for (const auto& unit : program.units) {
            append_fixture_vendor_links(*fixture, unit->module.name, out.vendor_needed);
        }
    }
    return out;
}

std::vector<std::string_view> vendor_archive_system_links(std::string_view vendor_lib,
                                                          std::string_view os) {
    if (vendor_lib == "aws-lc") {
        if (os == "windows") {
            return {"advapi32"};
        }
        if (os == "linux") {
            return {"pthread"};
        }
    } else if (vendor_lib == "argon2" || vendor_lib == "sqlite") {
        if (os == "linux") {
            return {"pthread"};
        }
    } else if (vendor_lib == "ngtcp2") {
        if (os == "windows") {
            return {"ws2_32"};
        }
    }
    return {};
}
} // namespace crux
