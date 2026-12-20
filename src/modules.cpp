#include "base/cancellation.h"
#include "base/string_hash.h"
#include "base/concurrency/worker_limits.h"
#include "base/concurrency/worker_pool.h"
#include "config.hpp"
#include "modules/discovery.h"
#include "source/module_lookup.h"
#include "diagnostic_rules.hpp"
#include "diagnostics/diagnostic.h"
#include "diagnostics/recovery.h"
#include "diagnostics/stop.h"
#include "language/lang_items.h"
#include "model/annotation.h"
#include "model/arena.h"
#include "model/ast.h"
#include "model/declarations.h"
#include "model/function.h"
#include "model/module.h"
#include "model/program.h"
#include "model/type.h"
#include "model/unit.h"
#include "source/body_skips.h"
#include "source/package_plan.h"
#include "modules/source_provider.h"
#include "platform/environment.h"
#include "platform/file_stat.h"
#include "source/source_origin.h"
#include "platform/files.h"
#include "modules/load_observer.h"
#include "support/stage_timer.h"
#include "analysis/module_admission.h"
#include "source/filesystem_probe.h"
#include "source/input_probe.h"
#include "source/shipped_std.h"
#include "source/source_file.h"
#include "source/source_limits.h"
#include "source/span.h"
#include "source/export_route.h"
#include "modules/snapshot_provider.h"
#include "modules/candidate.h"
#include "modules/path_scope.h"
#include "syntax/lexer.h"
#include "syntax/parser.h"
#include "syntax/selection.h"
#include "target.hpp"
#include "base/hash.h"
#include "utf8.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <filesystem>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <unordered_set>
#include <vector>

namespace crux {
namespace fs = std::filesystem;
namespace {
std::string ImportSpelling(const std::string& path) {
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

namespace {
class ModuleLoader final {
    Source& entry_;
    fs::path root_;
    Program program_;
    const SourcePlan* source_plan_;
    std::map<std::string, size_t> names_;
    std::set<size_t> active_, complete_;
    const ModuleReuse& reuse_;
    LoadObserver& observer_;
    const SourceProvider* sources_ = nullptr;
    // P2 b4 slice 2: bodies an import's module summary lets the loader leave unlexed.
    const BodySkips* body_skips_ = nullptr;
    SnapshotProvider& snapshots_;
    std::string root_pkg_label_override_;
    bool decl_only_std_ = false;
    // Lexes + parses an imported file, its summarized bodies left lazy when it can; any
    // surprise there (a diagnostic, an unconsumed skip) falls back to the full parse.
    // Touches only `source` and `module` (and body_skips' locked key cache): the prefetch
    // workers run it in parallel.
    void LexAndParse(Source& source, Module& module, std::vector<Span>* used_skips = nullptr,
                       bool decl_only = false) const {
        if (used_skips) {
            used_skips->clear();
        }
        if (decl_only) {
            StageTimer lex_scope(observer_.Timings(), "load_modules.lex");
            auto tokens = Lex(source);
            lex_scope.Stop();
            StageTimer parse_scope(observer_.Timings(), "load_modules.parse");
            module = ParseDeclOnly(source, tokens);
            parse_scope.Stop();
            if (used_skips) {
                for (const auto& f : module.functions) {
                    if (f.lazy_body.end != 0) {
                        used_skips->push_back(f.lazy_body);
                    }
                }
            }
            return;
        }
        if (body_skips_) {
            const auto spans = body_skips_->SkippedBodies(source);
            if (!spans.empty()) {
                const size_t diagnostics = source.diagnostics.size();
                const size_t warnings = source.warnings.size();
                bool taken = false;
                try {
                    StageTimer lex_scope(observer_.Timings(), "load_modules.lex");
                    auto tokens = LexSkipping(source, spans);
                    lex_scope.Stop();
                    if (tokens) {
                        StageTimer parse_scope(observer_.Timings(), "load_modules.parse");
                        module = Parse(source, *tokens);
                        parse_scope.Stop();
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
        StageTimer lex_scope(observer_.Timings(), "load_modules.lex");
        auto tokens = Lex(source);
        lex_scope.Stop();
        StageTimer parse_scope(observer_.Timings(), "load_modules.parse");
        module = Parse(source, tokens);
        parse_scope.Stop();
    }
    // LoadProgramPartial (D245): an import that stops in the module it loads (a syntax error
    // there, an error reported in that unit) is dropped like any failed import, not fatal.
    bool partial_ = false;
    // P2 b3 (D-P2.40): parallel load. Before the import walk, waves of frontend worker threads
    // read, validate, lex and parse every file the imports may name (paths guessed without
    // probing or logging), and answer the walk's filesystem probes for those paths. The walk
    // stays serial and unchanged: where it resolved a path a worker already answered it takes
    // that answer (or that parse) instead of asking the filesystem (or parsing) itself, so the
    // diagnostics, the inputs log and the unit order are exactly the serial load's. A guess the
    // walk never resolves is dropped unused. Overlays (LSP) and partial loads stay serial.
    struct Fetched {
        ModuleCandidate candidate;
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
        ModuleLinks fixups;
    };
    template <typename T> struct Answer {
        T value{};
        std::error_code error;
    };
    std::map<fs::path, Answer<bool>> exists_memo_, regular_memo_;
    std::map<fs::path, Answer<fs::path>> canonical_memo_, weak_memo_;
    std::map<std::pair<fs::path, fs::path>, bool> equivalent_memo_;
    struct Parsed {
        std::unique_ptr<Source> source;
        Module module;
        std::optional<FileStatMeta> read_stat;
        bool stopped = false; // validate / lex / parse threw Stop (diagnostics in source)
        bool from_snapshot = false;
        std::vector<Span> inactive_spans;
        ModuleLinks fixups;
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
        ModuleExportHop hop_meta;
        bool has_hop_meta = false;
        std::unordered_set<std::string> own_decls;
        std::unordered_set<std::string> pkg_only_decls;
        std::unordered_map<std::string, std::string> pub_reexports;
        std::unordered_set<std::string> non_pub_imports;
    };
    std::map<std::string, Parsed> prefetched_; // by canonical path, until the walk takes it
    StringUnorderedMap<ExportSummary> export_summary_cache_;
    DiscoveredRoutes discovered_export_routes_;
    std::map<std::string, FileIdentity> entry_identities_; // package id -> its entry file's
    std::map<std::string, FileStatMeta> entry_stats_;      // package id -> its entry file's stat
    // The paths request() + load() may resolve `name` to from a unit of `package` (local file,
    // dependency file or entry, std file); extra guesses only cost a probe.
    void GuessCandidates(const std::string& package, const std::string& name,
               std::vector<ModuleCandidate>& out) const {
        const auto push_rel = [&](const fs::path& base, std::string logical,
                                  const std::string& pkg_id, bool is_std = false) {
            std::replace(logical.begin(), logical.end(), '.', '/');
            out.push_back({base / (logical + ".agni"), pkg_id, is_std});
        };
        if (!source_plan_) {
            push_rel(root_, name, package);
        } else {
            const auto& owner = source_plan_->packages.at(package);
            push_rel(owner.source_root, name, package);
            const auto dot = name.find('.');
            if (auto found = owner.dependencies.find(name.substr(0, dot));
                found != owner.dependencies.end()) {
                const auto& target = source_plan_->packages.at(found->second);
                if (dot == std::string::npos) {
                    if (!target.entry.empty()) {
                        out.push_back({target.entry, found->second});
                    }
                } else {
                    push_rel(target.source_root, name.substr(dot + 1), found->second);
                }
            }
        }
        if ((name == "std" || name.starts_with("std.")) && !StdRoot().empty()) {
            push_rel(StdRoot(), name, package, true);
        }
    }
    void GuessImports(const Module& module, const std::string& package,
                       std::vector<ModuleCandidate>& out) const {
        for (const auto& import : module.imports) {
            if (import.path == Type::string_view_path || import.path == Type::cstr_path ||
                import.path == Type::wstr_path) {
                continue;
            }
            GuessCandidates(package, import.path, out);
            if (const auto dot = import.path.find_last_of('.'); dot != std::string::npos) {
                GuessCandidates(package, import.path.substr(0, dot), out); // `import m::Item;`
            }
        }
    }
    // One guess, on a worker: only `fetched` and the file's own Source / Module are written.
    // The filesystem calls serialize on Windows (4 threads ran a 1M wave as fast as 32), so each
    // answer costs one call where it can: one status for exists + regular, the canonical path's
    // weakly_canonical is itself (canonical is idempotent), the entry's identity is read once.
    void Fetch(Fetched& fetched) const {
        const auto& path = fetched.candidate.path;
        // Test hook (P2 b6): AGNI_INTERNAL_PREFETCH_FAULT=<file name> throws from this guess's
        // task, so test_prefetch_fault_refetches shows the walk asks the filesystem itself.
        static const auto fault = EnvironmentValue("AGNI_INTERNAL_PREFETCH_FAULT");
        if (fault && path.filename().string() == *fault) {
            throw std::runtime_error("AGNI_INTERNAL_PREFETCH_FAULT");
        }
        if (snapshots_.enabled) {
            fs::path canonical;
            FileStatMeta snap_stat{};
            if (snapshots_.Read(fetched.candidate.is_std, fetched.candidate.package, path,
                               {fetched.source, fetched.module, fetched.inactive_spans,
                                fetched.fixups, snap_stat, fetched.snapshot_stale},
                               &canonical)) {
                fetched.exists = true;
                fetched.regular = true;
                fetched.canonical = canonical;
                fetched.weak = canonical;
                if (const auto found_st = entry_stats_.find(fetched.candidate.package);
                    found_st != entry_stats_.end() &&
                    (snap_stat.file_id_lo != 0 || snap_stat.file_id_hi != 0) &&
                    (found_st->second.file_id_lo != 0 ||
                     found_st->second.file_id_hi != 0) &&
                    (snap_stat.dev != found_st->second.dev ||
                     snap_stat.file_id_lo != found_st->second.file_id_lo ||
                     snap_stat.file_id_hi != found_st->second.file_id_hi)) {
                    fetched.entry_equivalent = false;
                } else if (const auto found_id =
                               entry_identities_.find(fetched.candidate.package);
                           found_id != entry_identities_.end()) {
                    if (const auto identity = GetFileIdentity(fetched.canonical)) {
                        fetched.entry_equivalent = *identity == found_id->second;
                    }
                }
                fetched.read_stat = snap_stat;
                fetched.from_snapshot = true;
                fetched.parsed = true;
                return;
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
        if (const auto found = entry_identities_.find(fetched.candidate.package);
            found != entry_identities_.end()) {
            if (const auto identity = GetFileIdentity(fetched.canonical)) {
                fetched.entry_equivalent = *identity == found->second;
            }
        }
        if (snapshots_.enabled && !fetched.snapshot_stale) {
            FileStatMeta snap_stat{};
            if (snapshots_.Read(fetched.candidate.is_std, fetched.candidate.package,
                               fetched.canonical, {fetched.source, fetched.module,
                                                   fetched.inactive_spans, fetched.fixups,
                                                   snap_stat, fetched.snapshot_stale})) {
                fetched.read_stat = snap_stat;
                fetched.from_snapshot = true;
                fetched.parsed = true;
                return;
            }
        }
        ModuleAstLookup cached;
        const bool source_cached =
            reuse_.lookup(fetched.canonical, source_size_limit(), cached);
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
            auto read = ReadBounded(fetched.canonical, source_size_limit());
            if (read.status != BoundedRead::kOk) {
                return; // the walk reads it again and reports
            }
            fetched.source = std::make_unique<Source>(
                Source{fetched.canonical.string(), std::move(read.text), {}});
        }
        bool ast_reused = false;
        const bool decl_only = decl_only_std_ && fetched.candidate.is_std;
        std::vector<Span> used_skips;
        try {
            ast_reused =
                reuse_.decode(body_skips_, fetched.canonical, cached, *fetched.source, fetched.module);
            if (!ast_reused) {
                if (!source_cached) {
                    fetched.source->validate();
                }
                LexAndParse(*fetched.source, fetched.module, &used_skips, decl_only);
            }
        } catch (const Stop&) {
            fetched.stopped = true;
        }
        if (!decl_only && !ast_reused && !fetched.stopped && cached.stat) {
            reuse_.store(fetched.canonical, *cached.stat, *fetched.source, used_skips,
                                    fetched.module);
        }
        fetched.parsed = true;
    }
    // Main thread, after a wave: the answers into the memos, the parses into `prefetched`.
    void KeepFetched(Fetched& fetched) {
        const auto& path = fetched.candidate.path;
        exists_memo_.try_emplace(path, Answer<bool>{fetched.exists, fetched.exists_error});
        if (fetched.exists_error || !fetched.exists) {
            return;
        }
        regular_memo_.try_emplace(path, Answer<bool>{fetched.regular, fetched.regular_error});
        if (fetched.regular_error || !fetched.regular) {
            return;
        }
        canonical_memo_.try_emplace(path,
                                   Answer<fs::path>{fetched.canonical, fetched.canonical_error});
        if (fetched.canonical_error) {
            return;
        }
        weak_memo_.try_emplace(fetched.canonical,
                              Answer<fs::path>{fetched.weak, fetched.weak_error});
        if (fetched.entry_equivalent) {
            equivalent_memo_.try_emplace(
                {fetched.canonical, source_plan_->packages.at(fetched.candidate.package).entry},
                *fetched.entry_equivalent);
        }
        if (fetched.snapshot_stale) {
            snapshots_.MarkStale();
        }
        if (!fetched.parsed) {
            if (fetched.source) {
                ReleaseSource(*fetched.source); // the worker threw mid-parse
            }
            return;
        }
        if (prefetched_.contains(fetched.source->path)) {
            ReleaseSource(*fetched.source); // a second guess of one file (case variant)
            return;
        }
        auto key = fetched.source->path;
        prefetched_.emplace(std::move(key),
                           Parsed{std::move(fetched.source), std::move(fetched.module),
                                  fetched.read_stat, fetched.stopped, fetched.from_snapshot,
                                  std::move(fetched.inactive_spans), std::move(fetched.fixups),
                                  fetched.from_snapshot, fetched.candidate.package});
    }
    void ReleaseSource(const Source& source) const {
        if (body_skips_) {
            body_skips_->ForgetSource(source);
        }
    }
    void Prefetch() {
        if (sources_ || partial_) {
            return;
        }
        size_t workers = FrontendWorkers(SIZE_MAX);
        if (workers <= 1) {
            return;
        }
        StageTimer scope(observer_.Timings(), "load_modules.prefetch");
        (void)StdRoot(); // its one-time init on this thread, not raced by the workers
        if (source_plan_) {
            for (const auto& [id, package] : source_plan_->packages) {
                std::error_code error;
                if (!package.entry.empty() && fs::is_regular_file(package.entry, error)) {
                    if (const auto identity = GetFileIdentity(package.entry)) {
                        entry_identities_.emplace(id, *identity);
                    }
                    if (const auto st = QueryFileStat(package.entry)) {
                        entry_stats_.emplace(id, *st);
                    }
                }
            }
        }
        static const auto fault = EnvironmentValue("AGNI_INTERNAL_PREFETCH_FAULT");
        std::set<fs::path> seen;
        std::set<fs::path> full_wanted;
        std::unordered_map<std::string, std::set<std::string>> symbol_wanted;
        std::set<fs::path> missing_dirs;
        std::vector<ModuleCandidate> wave;
        const auto definitely_absent_by_dir = [&](const fs::path& candidate_path) -> bool {
            // Keep long/edge paths and fault-hooked filenames on the direct fs::status path so
            // OS filename errors and AGNI_INTERNAL_PREFETCH_FAULT behave identically.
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
            auto [it, fresh] = listings_.try_emplace(parent);
            Listing& listing = it->second;
            if (fresh) {
                std::error_code ec;
                fs::directory_iterator dit(parent, ec);
                if (ec) {
                    std::error_code st_ec;
                    const auto st = fs::status(parent, st_ec);
                    if (fs::status_known(st) && !fs::exists(st)) {
                        listings_.erase(it);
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
            if (snapshots_.enabled) {
                snapshots_.EnqueueDependencies(seed_path, package, is_std_seed, seen, wave);
            }
        };
        const auto enqueue_candidate = [&](ModuleCandidate cand, bool want_full,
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
            std::vector<ModuleCandidate> found;
            GuessCandidates(package, import.path, found);
            for (auto& candidate : found) {
                enqueue_candidate(std::move(candidate), true, {});
            }
            if (const auto dot = import.path.find_last_of('.'); dot != std::string::npos) {
                const std::string parent_mod = import.path.substr(0, dot);
                const std::string sym_name = import.path.substr(dot + 1);
                if (filter_exports && snapshots_.has_std && !StdRoot().empty() &&
                    (parent_mod == "std" || parent_mod.starts_with("std."))) {
                    if (const auto* route = snapshots_.FindRoute(parent_mod, sym_name)) {
                        std::vector<ModuleCandidate> routed;
                        GuessCandidates(package, route->target_module, routed);
                        for (auto& candidate : routed) {
                            enqueue_candidate(std::move(candidate), true, {});
                        }
                        return;
                    }
                }
                std::vector<ModuleCandidate> parent_cands;
                GuessCandidates(package, parent_mod, parent_cands);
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
        queue(program_.units[0]->module, program_.units[0]->package_id,
              !program_.units[0]->shipped_std);
        while (!wave.empty()) {
            PollCancellation();
            std::vector<Fetched> fetched;
            fetched.reserve(wave.size());
            for (auto& cand : wave) {
                if (definitely_absent_by_dir(cand.path)) {
                    exists_memo_.try_emplace(cand.path, Answer<bool>{false, {}});
                    continue;
                }
                fetched.emplace_back();
                fetched.back().candidate = std::move(cand);
            }
            wave.clear();
            if (fetched.empty()) {
                continue;
            }
            // A task that throws (out of memory) leaves its guess unanswered, and RunPool skips
            // the indexes after it: `answered` marks the guesses that really finished, and keep()
            // memoizes only those, so the walk asks the filesystem about the rest.
            if (fetched.size() == 1) {
                try {
                    Fetch(fetched[0]);
                    fetched[0].answered = true;
                } catch (...) { // NOLINT(bugprone-empty-catch): leave answered=false so the
                                // walk refetches on the main thread.
                }
            } else {
                (void)RunFrontendPool(std::min(workers, fetched.size()), fetched.size(),
                                        [&](size_t i) {
                                            Fetch(fetched[i]);
                                            fetched[i].answered = true;
                                            return true;
                                        });
            }
            for (auto& item : fetched) {
                if (!item.answered) {
                    if (item.source) {
                        ReleaseSource(*item.source); // the worker threw mid-parse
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
                KeepFetched(item);
            }
        }
    }
    std::optional<Parsed> TakePrefetched(const fs::path& path) {
        const auto found = prefetched_.find(path.string());
        if (found == prefetched_.end()) {
            return std::nullopt;
        }
        Parsed parsed = std::move(found->second);
        prefetched_.erase(found);
        return parsed;
    }
    // The walk's filesystem questions, answered from the memos the prefetch filled.
    bool ExistsOf(const fs::path& path, std::error_code& error) {
        if (const auto found = exists_memo_.find(path); found != exists_memo_.end()) {
            error = found->second.error;
            return found->second.value;
        }
        return fs::exists(path, error);
    }
    bool RegularOf(const fs::path& path, std::error_code& error) {
        if (const auto found = regular_memo_.find(path); found != regular_memo_.end()) {
            error = found->second.error;
            return found->second.value;
        }
        return fs::is_regular_file(path, error);
    }
    bool EquivalentOf(const fs::path& a, const fs::path& b) {
        if (const auto found = equivalent_memo_.find({a, b}); found != equivalent_memo_.end()) {
            return found->second;
        }
        return fs::equivalent(a, b); // throws, like before, on failure
    }
    fs::path CanonicalOf(const fs::path& path, std::error_code& error) {
        if (const auto found = canonical_memo_.find(path); found != canonical_memo_.end()) {
            error = found->second.error;
            return found->second.value;
        }
        return fs::canonical(path, error);
    }

  public:
    ~ModuleLoader() {
        for (const auto& [path, parsed] : prefetched_) {
            ReleaseSource(*parsed.source);
        }
    }
    ModuleLoader(const ModuleLoader&) = delete;
    ModuleLoader& operator=(const ModuleLoader&) = delete;
    ModuleLoader(ModuleLoader&&) = delete;
    ModuleLoader& operator=(ModuleLoader&&) = delete;

  private:
    // Open editor documents take precedence over disk; without a provider only disk is used.
    const std::string* Overlay(const fs::path& path) const {
        return sources_ ? sources_->Text(path) : nullptr;
    }
    // L4 (D642, D-C231): the root a unit's `@build::embed` paths must stay inside: its
    // package's root in a project build, the shipped std root for std, else the module root.
    fs::path EmbedRoot(const Unit& unit) const {
        if (unit.shipped_std && !StdRoot().empty()) {
            return StdRoot();
        }
        if (source_plan_ && !unit.package_id.empty()) {
            return source_plan_->packages.at(unit.package_id).root;
        }
        return root_;
    }
    // A Windows device name (`CON`, `nul.txt`, `COM1`, `LPT¹`, `CONIN$`): opens the device, not
    // a file, in any directory. Refused on every host so a package means the same everywhere.
    static bool DeviceName(std::string_view component) {
        auto stem = component.substr(0, component.find('.'));
        while (!stem.empty() && stem.back() == ' ') {
            stem.remove_suffix(1);
        }
        std::string upper;
        for (char c : stem) {
            upper += c >= 'a' && c <= 'z' ? static_cast<char>(c - 'a' + 'A') : c;
        }
        static constexpr std::array<std::string_view, 6> kFixed = {"CON", "PRN",    "AUX",
                                                                  "NUL", "CONIN$", "CONOUT$"};
        if (std::find(kFixed.begin(), kFixed.end(), upper) != kFixed.end()) {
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
    void ResolveEmbeds(Unit& unit) {
        AstArenaScope arena_scope(ensure_arena(unit.module).get());
        auto& source = *unit.source;
        for (const auto& site : unit.module.embeds) {
            auto& e = *site.node;
            if (!e.embed_pending) {
                continue;
            }
            const bool resolved = recover(source, [&] {
                if (e.literal == Expr::Literal::DirEntries) {
                    EmbedDir(unit, e);
                } else {
                    EmbedFile(unit, e);
                }
            });
            if (!resolved) {
                e.embed_pending = false; // reported; checked on as empty content
                e.text.clear();
                e.args.clear();
            }
        }
    }
    static void ValidateEmbedPath(Source& source, const std::string& spelled,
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
            if (DeviceName(component)) {
                refuse("'" + std::string(component) + "' is a reserved device name");
            }
            at = end + 1;
        }
    }
    void EmbedFile(Unit& unit, Expr& e) {
        auto& source = *unit.source;
        const std::string written = e.text;
        const std::string spelled =
            e.literal == Expr::Literal::Bytes ? "@build::embed" : "@build::embed_text";
        const auto refuse = [&](const std::string& why) {
            source.fail("E0890", spelled + " path '" + written + "' refused: " + why, e.span);
        };
        ValidateEmbedPath(source, spelled, written, e.span);
        std::error_code error;
        const auto allowed = fs::canonical(EmbedRoot(unit), error);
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
            if (!lexical && !WithinRoot(weak, allowed)) {
                refuse("it resolves outside the package root");
            }
            source.fail("E0891", "cannot find file '" + written + "' for " + spelled, e.span);
        }
        RecordProbe(InputProbe::Canonical, joined, ProbePathBytes(path));
        if (!WithinRoot(path, allowed)) {
            refuse("it resolves outside the package root (symlink or junction escape)");
        }
        const bool regular = fs::is_regular_file(path, error);
        RecordProbe(InputProbe::Regular, path, regular && !error);
        if (error || !regular) {
            source.fail("E0891", "'" + written + "' is not a regular file (" + spelled + ")",
                        e.span);
        }
        InternalRaceHook("AGNI_INTERNAL_EMBED_RACE");
        // HX1.7 (L1346 / L1348, D-C331): the read re-checks the opened handle, so a link
        // swapped in after the checks above is refused, and so is a hard link.
        auto read = ReadBoundedConfined(path, embed_size_limit(), allowed);
        if (read.status == BoundedRead::kOutside) {
            refuse("it resolves outside the package root (a link swapped in after the check)");
        }
        if (read.status == BoundedRead::kHardLink) {
            refuse("the file has more than one name (hard link)");
        }
        if (read.status == BoundedRead::kTooLarge) {
            source.fail("E0892",
                        "'" + written + "' exceeds the embed limit of " +
                            std::to_string(embed_size_limit()) + " bytes (" + spelled + ")",
                        e.span);
        }
        if (read.status != BoundedRead::kOk) {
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
    void EmbedDir(Unit& unit, Expr& e) {
        auto& source = *unit.source;
        const std::string written = e.text;
        const std::string spelled = "@build::embed_dir";
        const auto refuse = [&](const std::string& why) {
            source.fail("E0890", spelled + " path '" + written + "' refused: " + why, e.span);
        };
        ValidateEmbedPath(source, spelled, written, e.span);
        std::error_code error;
        const auto allowed = fs::canonical(EmbedRoot(unit), error);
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
            if (!lexical && !WithinRoot(weak, allowed)) {
                refuse("it resolves outside the package root");
            }
            source.fail("E0891", "cannot find directory '" + written + "' for " + spelled, e.span);
        }
        RecordProbe(InputProbe::Canonical, joined, ProbePathBytes(dir_path));
        if (!WithinRoot(dir_path, allowed)) {
            refuse("it resolves outside the package root (symlink or junction escape)");
        }
        const bool is_dir = fs::is_directory(dir_path, error);
        RecordProbe(InputProbe::Directory, dir_path, is_dir && !error);
        if (error || !is_dir) {
            source.fail("E0891", "'" + written + "' is not a directory (" + spelled + ")", e.span);
        }
        struct CollectedEntry {
            std::string rel_path;
            std::string canon_path;
            std::string bytes;
        };
        std::set<std::string> visited_dirs;
        visited_dirs.insert(ProbePathBytes(dir_path));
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
            RecordProbe(InputProbe::DirListing, cur_dir, DirectoryListingProbe(cur_dir));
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
                const std::string name = ProbePathBytes(entry_path.filename());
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
                RecordProbe(InputProbe::Canonical, entry_path,
                     ce ? std::string("!") : ProbePathBytes(canon));
                if (ce) {
                    source.fail("E0891", msg_spelled("cannot resolve '", rel, "'"), e.span);
                }
                if (!WithinRoot(canon, allowed)) {
                    refuse("'" + rel +
                           "' resolves outside the package root (symlink or junction escape)");
                }
                std::error_code st_ec;
                const bool child_dir = fs::is_directory(canon, st_ec);
                if (!st_ec && child_dir) {
                    const std::string key = ProbePathBytes(canon);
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
                auto read = ReadBoundedConfined(canon, max_file, allowed);
                if (read.status == BoundedRead::kOutside) {
                    refuse("'" + rel +
                           "' resolves outside the package root (a link swapped in after the "
                           "check)");
                }
                if (read.status == BoundedRead::kHardLink) {
                    refuse("'" + rel + "' has more than one name (hard link)");
                }
                if (read.status == BoundedRead::kTooLarge) {
                    source.fail("E0892",
                                msg_spelled("'", rel, "' exceeds the embed limit of ",
                                            std::to_string(max_file), " bytes"),
                                e.span);
                }
                if (read.status != BoundedRead::kOk) {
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
        fs::path module_root, path, allowed_root;
        bool package_entry = false;
        bool shipped_std = false;
    };
    Request ResolveRequest(Unit& unit, const Import& import, const std::string& name) {
        Request result;
        result.package_id = unit.package_id;
        result.logical_name = name;
        result.module_root = root_;
        if (source_plan_) {
            const auto& owner = source_plan_->packages.at(unit.package_id);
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
                    local_exists = Probe(unit, import, result.module_root / (local + ".agni"));
                }
                return *local_exists;
            };
            if (found != owner.dependencies.end() && partial_ && unit.source == &entry_ &&
                local_probe()) {
                found = owner.dependencies.end();
            }
            if (found != owner.dependencies.end()) {
                if (local_probe() || names_.contains(unit.package_id + '.' + name)) {
                    unit.source->fail(
                        "E0113", "dependency alias conflicts with a local module: '" + alias + "'",
                        import.span);
                }
                result.package_id = found->second;
                const auto& target = source_plan_->packages.at(result.package_id);
                result.module_root = target.source_root;
                result.package_entry = dot == std::string::npos;
                if (result.package_entry) {
                    result.path = target.entry;
                    result.allowed_root = target.root;
                } else {
                    result.logical_name = name.substr(dot + 1);
                }
            }
        }
        result.key = source_plan_ ? result.package_id +
                                       (result.package_entry ? "#entry" : "." + result.logical_name)
                                 : name;
        if (!result.package_entry) {
            auto relative = result.logical_name;
            std::replace(relative.begin(), relative.end(), '.', '/');
            result.path = result.module_root / (relative + ".agni");
            result.allowed_root = result.module_root;
        }
        // D549 (lead override) + D554: `std` is a reserved root. A `std.*` module always comes from
        // the shipped stdlib/; a local file at that path would shadow it (supply-chain confusion),
        // so it is E0116 instead of a silent override. Inside stdlib/ the two paths coincide.
        if (!result.package_entry && (name == "std" || name.starts_with("std."))) {
            const bool inside_std = !StdRoot().empty() && WithinRoot(result.path, StdRoot());
            if (!inside_std && Probe(unit, import, result.path)) {
                unit.source->fail("E0116",
                                  "local module '" + ImportSpelling(import.path) +
                                      "' is under the reserved root 'std'; the shipped std cannot "
                                      "be shadowed - rename the local module",
                                  import.span);
            }
        }
        if (!result.package_entry && (name == "std" || name.starts_with("std.")) &&
            !StdRoot().empty()) {
            auto relative = name;
            std::replace(relative.begin(), relative.end(), '.', '/');
            result.module_root = result.allowed_root = StdRoot();
            result.path = result.module_root / (relative + ".agni");
            result.logical_name = name;
            result.key = "std#" + name;
            result.shipped_std = true;
        }
        return result;
    }
    // A shipped std file checked as the root unit (`agni check stdlib/std/...`, an editor open
    // on stdlib/) has the std privileges its imported copy has (D556 primitive retypes). The
    // canonical path decides, so a user file that only declares `module std.x` gets none;
    // canonicalizing resolves symlinks and, on Windows, the real case of every existing component.
    // The logged probe puts the answer in the inputs log, so a retargeted link or junction
    // invalidates a reused analysis instead of keeping a stale privilege decision.
    bool ShippedStdEntry(const std::string& name) {
        if (StdRoot().empty() || (name != "std" && !name.starts_with("std."))) {
            return false;
        }
        std::error_code error;
        const auto path = WeaklyCanonicalPath(fs::path(entry_.path), error);
        return !error && WithinRoot(path, StdRoot());
    }
    static const fs::path& StdRoot() {
        return shipped_std_root();
    }
    // Logged is_regular_file / equivalent (they throw on failure, like the unlogged calls did).
    // An open editor document counts as a regular file even before it is saved.
    bool EntryFile(const fs::path& path) {
        bool result = Overlay(path) != nullptr;
        if (!result) {
            // P2 b3: one answer per package entry (asked once per load), not one per call.
            if (const auto found = regular_memo_.find(path); found != regular_memo_.end()) {
                result = found->second.value;
            } else {
                result = fs::is_regular_file(path); // throws, like before, on failure
                regular_memo_.emplace(path, Answer<bool>{result, {}});
            }
        }
        RecordProbe(InputProbe::Regular, path, result);
        return result;
    }
    bool EquivalentFiles(const fs::path& a, const fs::path& b) {
        // Unsaved documents have no file identity: compare their resolved paths instead.
        const bool result = sources_ && !(fs::exists(a) && fs::exists(b))
                                ? fs::weakly_canonical(a) == fs::weakly_canonical(b)
                                : EquivalentOf(a, b);
        RecordProbe(InputProbe::Equivalent, a, result, b);
        return result;
    }
    // Filesystem probes on import-derived paths never throw: a name the host cannot represent
    // (too long, invalid) is a diagnosis at the import, not an internal compiler error.
    [[noreturn]] static void Unusable(Unit& unit, const Import& import,
                                      const std::error_code& error) {
        if (error == std::errc::filename_too_long) {
            unit.source->fail("E0002",
                              "module import '" + ImportSpelling(import.path) +
                                  "' names a path longer than the host allows",
                              import.span);
        }
        unit.source->fail("E0110",
                          "cannot resolve module import '" + ImportSpelling(import.path) +
                              "': " + error.message(),
                          import.span);
    }
    // P1c 15 (D42): every filesystem answer the program depends on goes to
    // Program::inputs_log, negative ones included, so the no-op fast path can replay it.
    void RecordProbe(InputProbe::Kind kind, const fs::path& path, std::string result,
              const fs::path& other = {}) {
        program_.inputs_log.push_back({kind, ProbePathBytes(path),
                                      other.empty() ? std::string() : ProbePathBytes(other),
                                      std::move(result)});
    }
    void RecordProbe(InputProbe::Kind kind, const fs::path& path, bool result,
              const fs::path& other = {}) {
        RecordProbe(kind, path, std::string(result ? "1" : "0"), other);
    }
    static std::optional<SourceOrigin::DiskStamp> DiskStamp(const fs::path& path) {
        std::error_code error;
        SourceOrigin::DiskStamp stamp;
        stamp.size = fs::file_size(path, error);
        if (!error) {
            stamp.time = fs::last_write_time(path, error);
        }
        return error ? std::nullopt : std::optional{stamp};
    }
    // SO.1 (D-B3): on case-insensitive systems (Windows, macOS by default) `std/time/Duration.agni`
    // exists when `std/time/duration.agni` does, so the symbol import `std::time::Duration` would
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
    std::map<fs::path, Listing> listings_;
    bool ExactCase(const fs::path& path) {
        auto [found, fresh] = listings_.try_emplace(path.parent_path());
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
    bool ProbePath(const fs::path& path, std::error_code& error) {
        bool found = Overlay(path) || ExistsOf(path, error);
        if (error) {
            return false;
        }
        if (found && !Overlay(path)) {
            found = ExactCase(path);
        }
        RecordProbe(InputProbe::Exists, path, found);
        return found;
    }
    bool Probe(Unit& unit, const Import& import, const fs::path& path) {
        std::error_code error;
        const bool found = ProbePath(path, error);
        if (error) {
            Unusable(unit, import, error);
        }
        return found;
    }
    bool Available(Unit& unit, const Import& import, const Request& requested) {
        return names_.contains(requested.key) ||
               (!requested.path.empty() && Probe(unit, import, requested.path));
    }
    // Loader::load's file part (shared with the Agni load walk's host, D-P3.60): `path` must
    // be a regular file whose canonical form (written back to `path`) lies within
    // `allowed_root`; it is read within the source size limit, validated, lexed, parsed and
    // target-selected into a new unit (`dependency`). Anything else is the failure it reports
    // (Unusable leaves `error` set). A diagnostic in the loaded file is a Stop; a read failure
    // other than the size or file kind throws runtime_error.
    enum class Opened { kOk, kMissing, kUnusable, kOutside, kTooLarge, kNotRegular };
    Opened OpenUnit(fs::path& path, const fs::path& allowed_root, bool shipped_std,
                     const std::string& package_id, size_t& dependency, std::error_code& error) {
        const auto* open = Overlay(path);
        bool regular = open != nullptr;
        if (!regular) {
            regular = ProbePath(path, error);
            if (error) {
                return Opened::kUnusable;
            }
            regular = regular && RegularOf(path, error);
        }
        if (!error) {
            RecordProbe(InputProbe::Regular, path, regular);
        }
        if (!regular) {
            return error ? Opened::kUnusable : Opened::kMissing;
        }
        const auto requested_path = path;
        // An open document need not exist on disk yet: it resolves lexically.
        path = open && !fs::exists(path, error) ? fs::weakly_canonical(path, error)
                                                : CanonicalOf(path, error);
        if (error) {
            return Opened::kUnusable;
        }
        RecordProbe(InputProbe::Canonical, requested_path, ProbePathBytes(path));
        if (!WithinRoot(path, allowed_root)) {
            return Opened::kOutside;
        }
        // Overlay text gets the same size bound as a disk read.
        if (const auto* resolved = Overlay(path)) {
            open = resolved;
        }
        // P2 b3: a file the prefetch parsed is taken as is (the same read, validate, lex and
        // parse ran on a worker); anything else is read and parsed here.
        auto hit = open ? std::nullopt : TakePrefetched(path);
        const bool snapshot_allowed = snapshots_.enabled && snapshots_.CanRead(shipped_std, package_id);
        // Never hydrate a non-`shipped_std` import from `std.cxmod` or unconfigured package.
        if (hit && hit->from_snapshot && !snapshot_allowed) {
            hit.reset();
        }
        // Phase 8A / L4.9: also check `std.cxmod` or `<pkg>.cxpkgmod` directly here (covers `-j
        // 1`).
        if (!hit && !open && snapshot_allowed) {
            std::unique_ptr<Source> snap_src;
            Module snap_mod;
            std::vector<Span> snap_inactive;
            ModuleLinks snap_fixups;
            FileStatMeta snap_stat{};
            bool snap_stale = false;
            if (snapshots_.Read(shipped_std, package_id, path, {snap_src, snap_mod, snap_inactive, snap_fixups, snap_stat, snap_stale})) {
                hit.emplace(Parsed{std::move(snap_src), std::move(snap_mod), snap_stat, false, true,
                                   std::move(snap_inactive), std::move(snap_fixups), true,
                                   package_id});
            } else if (snap_stale) {
                snapshots_.MarkStale();
            }
        }
        ModuleAstLookup cached;
        bool source_cached = false;
        StageTimer read_scope(observer_.Timings(), "load_modules.read");
        const auto before = !open && sources_ ? DiskStamp(path) : std::nullopt;
        BoundedRead read{BoundedRead::kOk, {}};
        if (!hit) {
            if (open) {
                read = open->size() > source_size_limit() ? BoundedRead{BoundedRead::kTooLarge, {}}
                                                          : BoundedRead{BoundedRead::kOk, *open};
            } else {
                source_cached = reuse_.lookup(path, source_size_limit(), cached);
                if (source_cached || !cached.source_text.empty()) {
                    read = BoundedRead{BoundedRead::kOk, std::move(cached.source_text)};
                } else {
                    read = ReadBounded(path, source_size_limit());
                }
            }
        }
        const auto after = before ? DiskStamp(path) : std::nullopt;
        read_scope.Stop();
        if (read.status == BoundedRead::kTooLarge) {
            return Opened::kTooLarge;
        }
        if (read.status == BoundedRead::kNotRegular) {
            return Opened::kNotRegular;
        }
        if (read.status != BoundedRead::kOk) {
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
        loaded->origin.read_stat = hit ? hit->read_stat : cached.stat;
        if (before && after && before->size == after->size && before->time == after->time &&
            after->size == loaded->source->text.size()) {
            loaded->origin.disk_stamp = after;
        }
        dependency = program_.units.size();
        program_.units.push_back(std::move(loaded));
        auto& target = *program_.units[dependency];
        observer_.Advance(target.source->path);
        if (hit) {
            target.module = std::move(hit->module);
            if (hit->from_snapshot && snapshot_allowed) {
                target.inactive_spans = std::move(hit->inactive_spans);
                target.snapshot_hydrated = true;
                snapshots_.Attach(dependency, std::move(hit->fixups));
                return Opened::kOk;
            }
            if (hit->target_selected && hit->selected_package == package_id) {
                target.inactive_spans = std::move(hit->inactive_spans);
                adopt_failures(*target.source);
                if (hit->stopped || !target.source->diagnostics.empty()) {
                    throw Stop{};
                }
                RefuseStdOnly(target);
                return Opened::kOk;
            }
            adopt_failures(*target.source); // numbered on the worker; renumber in walk order
            if (hit->stopped) {
                throw Stop{};
            }
        } else {
            const bool ast_reused =
                !open && reuse_.decode(body_skips_, path, cached, *target.source, target.module);
            if (!ast_reused) {
                if (!source_cached) {
                    target.source->validate();
                }
                const bool decl_only = decl_only_std_ && shipped_std;
                std::vector<Span> used_skips;
                LexAndParse(*target.source, target.module, &used_skips, decl_only);
                if (!decl_only && !open && cached.stat) {
                    reuse_.store(path, *cached.stat, *target.source, used_skips,
                                            target.module);
                }
            }
        }
        if (!target.source->diagnostics.empty()) {
            throw Stop{};
        }
        RefuseStdOnly(target);
        std::optional<BuildConfig> package_build;
        SelectTarget(*target.source, target.module,
                      program_.build.for_package(package_id, package_build), target.inactive_spans);
        return Opened::kOk;
    }
    size_t LoadUnit(Unit& unit, const Import& import, const Request& requested) {
        if (names_.contains(requested.key)) {
            return names_.at(requested.key);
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
        const auto opened = OpenUnit(path, requested.allowed_root, requested.shipped_std,
                                      requested.package_id, dependency, error);
        switch (opened) {
        case Opened::kOk:
            break;
        case Opened::kMissing:
            unit.source->fail("E0110",
                              "cannot find module or symbol import '" +
                                  ImportSpelling(import.path) + "' under " +
                                  requested.module_root.string(),
                              import.span);
        case Opened::kUnusable:
            Unusable(unit, import, error);
        case Opened::kOutside:
            unit.source->fail("E0114", "module resolves outside the declared module root",
                              import.span);
        case Opened::kTooLarge:
            unit.source->fail("E0002",
                              "imported module '" + ImportSpelling(import.path) + "' exceeds " +
                                  source_size_limit_text(),
                              import.span);
        case Opened::kNotRegular:
            unit.source->fail("E0110",
                              "module import '" + ImportSpelling(import.path) +
                                  "' does not resolve to a regular file",
                              import.span);
        }
        auto& target = *program_.units[dependency];
        const bool hydrated_pkg_unit =
            target.snapshot_hydrated && !target.shipped_std && source_plan_;
        if (!requested.package_entry) {
            const std::string expected_name =
                hydrated_pkg_unit ? (requested.package_id + '.' + requested.logical_name)
                                  : requested.logical_name;
            if (target.module.name != expected_name) {
                unit.source->fail("E0112",
                                  "import '" + ImportSpelling(import.path) +
                                      "' resolved to a file declaring module '" +
                                      ImportSpelling(target.module.name) + "'",
                                  import.span);
            }
        }
        target.package_id = requested.package_id;
        if (source_plan_ && !target.shipped_std && !hydrated_pkg_unit) {
            // D782: shipped std keeps its own names (all under `std.`; a user package `std`
            // declaring the same path stops at E0112), so the std paths the compiler names
            // match in package builds too.
            target.module.name = requested.package_id + '.' + target.module.name;
        }
        if (names_.contains(target.module.name) && names_.at(target.module.name) != dependency) {
            unit.source->fail("E0112", "two source files declare the same package/module identity",
                              import.span);
        }
        names_[requested.key] = dependency;
        names_[target.module.name] = dependency;
        if (source_plan_) {
            const auto& package = source_plan_->packages.at(requested.package_id);
            if (!package.entry.empty() && EntryFile(package.entry) &&
                EquivalentFiles(path, package.entry)) {
                names_[requested.package_id + "#entry"] = dependency;
            }
        }
        return dependency;
    }
    Unit::ImportedSymbol ResolveSymbol(Unit& unit, const Import& import, size_t dependency,
                                const std::string& name) {
        const auto& target = program_.units[dependency]->module;
        std::optional<Unit::ImportedSymbol> result;
        auto find = [&](const auto& declarations, Unit::ImportedSymbol::Kind kind) {
            for (const auto& declaration : declarations) {
                if (declaration.name == name) {
                    if (!declaration.public_symbol) {
                        unit.source->fail("E0111",
                                          "imported symbol '" + ImportSpelling(import.path) +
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
                              "imported symbol '" + ImportSpelling(import.path) +
                                  "' is std-internal (pub(std)); use the public std API",
                              import.span);
        }
        if (result && target.is_pkg_only(name) && !same_package(unit, *program_.units[dependency])) {
            unit.source->fail("E0111",
                              "imported symbol '" + ImportSpelling(import.path) +
                                  "' is package-internal (pub(pkg)) in another package",
                              import.span);
        } else if (result && import.public_symbol && target.is_pkg_only(name)) {
            // A re-export would hand the item to other packages.
            unit.source->fail("E0111",
                              "'" + ImportSpelling(import.path) +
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
                                      "imported symbol '" + ImportSpelling(import.path) +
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
            const auto& bound = program_.units[dependency]->imported_symbols;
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
    Frame EnterUnit(size_t index) {
        auto& unit = *program_.units[index];
        active_.insert(index);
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
    bool BuildRequestIfValid(const std::string& pkg_id, const std::string& name,
                                Request& result) {
        result = Request{};
        result.package_id = pkg_id;
        result.logical_name = name;
        result.module_root = root_;
        if (source_plan_) {
            const auto& owner = source_plan_->packages.at(pkg_id);
            result.module_root = owner.source_root;
            const auto dot = name.find('.');
            const auto alias = name.substr(0, dot);
            auto local = name;
            std::replace(local.begin(), local.end(), '.', '/');
            if (auto found = owner.dependencies.find(alias); found != owner.dependencies.end()) {
                std::error_code ec;
                if (ProbePath(result.module_root / (local + ".agni"), ec) || ec ||
                    names_.contains(pkg_id + '.' + name)) {
                    return false;
                }
                result.package_id = found->second;
                const auto& target = source_plan_->packages.at(result.package_id);
                result.module_root = target.source_root;
                result.package_entry = dot == std::string::npos;
                if (result.package_entry) {
                    result.path = target.entry;
                    result.allowed_root = target.root;
                } else {
                    result.logical_name = name.substr(dot + 1);
                }
            }
        }
        result.key = source_plan_ ? result.package_id +
                                       (result.package_entry ? "#entry" : "." + result.logical_name)
                                 : name;
        if (!result.package_entry) {
            auto relative = result.logical_name;
            std::replace(relative.begin(), relative.end(), '.', '/');
            result.path = result.module_root / (relative + ".agni");
            result.allowed_root = result.module_root;
        }
        if (!result.package_entry && (name == "std" || name.starts_with("std."))) {
            const bool inside_std = !StdRoot().empty() && WithinRoot(result.path, StdRoot());
            std::error_code ec;
            if (!inside_std && (ProbePath(result.path, ec) || ec)) {
                return false;
            }
            if (!StdRoot().empty()) {
                auto relative = name;
                std::replace(relative.begin(), relative.end(), '.', '/');
                result.module_root = result.allowed_root = StdRoot();
                result.path = result.module_root / (relative + ".agni");
                result.logical_name = name;
                result.key = "std#" + name;
                result.shipped_std = true;
            }
        }
        return true;
    }

    const ExportSummary* PeekExportSummary(const Request& req) {
        if (req.package_entry || req.path.empty()) {
            return nullptr;
        }
        const std::string cache_key = req.key + "|" + req.package_id + "|" + req.path.string();
        if (const auto it = export_summary_cache_.find(cache_key);
            it != export_summary_cache_.end()) {
            return &it->second;
        }
        ExportSummary summary;
        summary.package_id = req.package_id;

        fs::path path = req.path;
        const auto* open = Overlay(path);
        bool regular = open != nullptr;
        std::error_code error;
        if (!regular) {
            regular = ProbePath(path, error);
            if (!error) {
                regular = regular && RegularOf(path, error);
            }
        }
        if (!error) {
            RecordProbe(InputProbe::Regular, path, regular);
        }
        if (error || !regular) {
            return &export_summary_cache_.emplace(cache_key, std::move(summary)).first->second;
        }
        const auto requested_path = path;
        path = open && !fs::exists(path, error) ? fs::weakly_canonical(path, error)
                                                : CanonicalOf(path, error);
        if (error) {
            return &export_summary_cache_.emplace(cache_key, std::move(summary)).first->second;
        }
        RecordProbe(InputProbe::Canonical, requested_path, ProbePathBytes(path));
        if (!WithinRoot(path, req.allowed_root)) {
            return &export_summary_cache_.emplace(cache_key, std::move(summary)).first->second;
        }
        if (const auto* resolved = Overlay(path)) {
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
                return &export_summary_cache_.emplace(cache_key, std::move(summary)).first->second;
            }
            const bool decl_only = decl_only_std_ && req.shipped_std;
            overlay_src = std::make_unique<Source>(Source{path.string(), *open, {}});
            try {
                overlay_src->validate();
                std::vector<Span> used_skips;
                LexAndParse(*overlay_src, overlay_mod, &used_skips, decl_only);
            } catch (const Stop&) {
                return &export_summary_cache_.emplace(cache_key, std::move(summary)).first->second;
            }
            if (!overlay_src->diagnostics.empty()) {
                return &export_summary_cache_.emplace(cache_key, std::move(summary)).first->second;
            }
            std::optional<BuildConfig> package_build;
            std::vector<Span> inactive;
            try {
                SelectTarget(*overlay_src, overlay_mod,
                              program_.build.for_package(req.package_id, package_build), inactive);
            } catch (const Stop&) {
                return &export_summary_cache_.emplace(cache_key, std::move(summary)).first->second;
            }
            src_ptr = overlay_src.get();
            mod_ptr = &overlay_mod;
        } else {
            const std::string pkey = path.string();
            auto p_it = prefetched_.find(pkey);
            if (p_it == prefetched_.end()) {
                std::optional<Parsed> fresh;
                if (snapshots_.enabled && snapshots_.CanRead(req.shipped_std, req.package_id)) {
                    std::unique_ptr<Source> snap_src;
                    Module snap_mod;
                    std::vector<Span> snap_inactive;
                    ModuleLinks snap_fixups;
                    FileStatMeta snap_stat{};
                    bool snap_stale = false;
                    if (snapshots_.Read(req.shipped_std, req.package_id, path, {snap_src, snap_mod, snap_inactive, snap_fixups, snap_stat, snap_stale})) {
                        fresh.emplace(Parsed{std::move(snap_src), std::move(snap_mod), snap_stat,
                                             false, true, std::move(snap_inactive),
                                             std::move(snap_fixups), true, req.package_id});
                    } else if (snap_stale) {
                        snapshots_.MarkStale();
                    }
                }
                if (!fresh) {
                    ModuleAstLookup cached;
                    const bool source_cached =
                        reuse_.lookup(path, source_size_limit(), cached);
                    BoundedRead read{BoundedRead::kOk, {}};
                    if (source_cached || !cached.source_text.empty()) {
                        read = BoundedRead{BoundedRead::kOk, std::move(cached.source_text)};
                    } else {
                        read = ReadBounded(path, source_size_limit());
                    }
                    if (read.status != BoundedRead::kOk) {
                        return &export_summary_cache_.emplace(cache_key, std::move(summary))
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
                    const bool decl_only = decl_only_std_ && req.shipped_std;
                    try {
                        if (!reuse_.decode(body_skips_, path, cached, *src, mod)) {
                            if (!source_cached) {
                                src->validate();
                            }
                            std::vector<Span> used_skips;
                            LexAndParse(*src, mod, &used_skips, decl_only);
                            if (!decl_only && cached.stat) {
                                reuse_.store(path, *cached.stat, *src, used_skips, mod);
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
                p_it = prefetched_.emplace(pkey, std::move(*fresh)).first;
            }
            auto& parsed = p_it->second;
            if (parsed.stopped || !parsed.source->diagnostics.empty()) {
                return &export_summary_cache_.emplace(cache_key, std::move(summary)).first->second;
            }
            if (!parsed.target_selected || parsed.selected_package != req.package_id) {
                std::optional<BuildConfig> package_build;
                parsed.inactive_spans.clear();
                try {
                    SelectTarget(*parsed.source, parsed.module,
                                  program_.build.for_package(req.package_id, package_build),
                                  parsed.inactive_spans);
                } catch (const Stop&) {
                    parsed.stopped = true;
                    return &export_summary_cache_.emplace(cache_key, std::move(summary))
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
            return &export_summary_cache_.emplace(cache_key, std::move(summary)).first->second;
        }
        const bool pkg_snap_prefixed = !req.shipped_std && snapshots_.NamesPackage(req.package_id) &&
                                       mod.name == req.package_id + '.' + req.logical_name;
        if (mod.name != req.logical_name && !pkg_snap_prefixed) {
            return &export_summary_cache_.emplace(cache_key, std::move(summary)).first->second;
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
                    return &export_summary_cache_.emplace(cache_key, std::move(summary))
                                .first->second;
                }
            } else {
                summary.non_pub_imports.insert(imp.alias);
            }
        }
        for (const auto& conf : mod.conformances) {
            summary.pub_reexports.erase(conf.target.name.str());
        }
        if (req.shipped_std && !from_overlay && !StdRoot().empty() &&
            WithinRoot(path, StdRoot())) {
            const fs::path rel = path.lexically_relative(StdRoot());
            if (!rel.empty() && *rel.begin() != "..") {
                FileStatMeta st{};
                if (stat_meta) {
                    st = *stat_meta;
                } else if (auto q = QueryFileStat(path)) {
                    st = *q;
                }
                if (st.size == src_ptr->text.size() &&
                    src_ptr->text.size() <= std::numeric_limits<uint32_t>::max()) {
                    Hasher sh;
                    sh.Update(src_ptr->text);
                    summary.hop_meta = ModuleExportHop{
                        mod.name,
                        rel.generic_string(),
                        sh.GetDigest(),
                        st,
                        static_cast<uint32_t>(src_ptr->text.size()),
                        snapshots_.NowNs(),
                    };
                    summary.has_hop_meta = true;
                }
            }
        }
        summary.usable = true;
        return &export_summary_cache_.emplace(cache_key, std::move(summary)).first->second;
    }

    void RecordBypassedHop(Unit& importer, const fs::path& canon_path,
                             std::string source_bytes) const {
        const std::string pstr = canon_path.string();
        for (const auto& existing : importer.embedded) {
            if (existing.path == pstr) {
                return;
            }
        }
        importer.embedded.push_back({pstr, std::move(source_bytes)});
    }

    bool ResolveExportRoute(Unit& importer, const Request& start_req,
                              const std::string& start_sym, Request& out_req,
                              std::string& out_sym) {
        if (importer.shipped_std || start_req.package_entry || names_.contains(start_req.key)) {
            return false;
        }
        if (start_req.shipped_std && snapshots_.has_std && !sources_ && !StdRoot().empty()) {
            if (const auto* route =
                    snapshots_.FindRoute(start_req.logical_name, start_sym)) {
                const int64_t now_ns = snapshots_.NowNs();
                bool hops_fresh = !route->hops.empty();
                std::vector<std::pair<fs::path, std::string>> hop_files;
                for (const auto& hop : route->hops) {
                    const fs::path hop_path = StdRoot() / fs::path(hop.rel_path);
                    if (Overlay(hop_path)) {
                        hops_fresh = false;
                        break;
                    }
                    if (!snapshots_.HopFresh(hop, hop_path, now_ns)) {
                        hops_fresh = false;
                        break;
                    }
                    std::error_code ec;
                    const fs::path canon = CanonicalOf(hop_path, ec);
                    if (ec || !WithinRoot(canon, StdRoot())) {
                        hops_fresh = false;
                        break;
                    }
                    const auto read = ReadBounded(canon, source_size_limit());
                    if (read.status != BoundedRead::kOk) {
                        hops_fresh = false;
                        break;
                    }
                    RecordProbe(InputProbe::Regular, hop_path, true);
                    RecordProbe(InputProbe::Canonical, hop_path, ProbePathBytes(canon));
                    hop_files.emplace_back(canon, read.text);
                }
                if (hops_fresh) {
                    Request target_req;
                    if (BuildRequestIfValid(importer.package_id, route->target_module,
                                               target_req) &&
                        target_req.shipped_std) {
                        for (auto& [canon, bytes] : hop_files) {
                            RecordBypassedHop(importer, canon, std::move(bytes));
                        }
                        out_req = std::move(target_req);
                        out_sym = route->target_symbol;
                        discovered_export_routes_.insert_or_assign(
                            {route->from_module, route->symbol_name}, *route);
                        return true;
                    }
                } else {
                    snapshots_.MarkStale();
                }
            }
        }

        struct HopStep {
            std::string from_module;
            std::string sym_name;
            fs::path canon_path;
            std::string hop_source_bytes;
            ModuleExportHop hop_meta;
            bool has_hop_meta = false;
        };
        std::vector<HopStep> trace;
        std::unordered_set<std::string> visited;
        Request cur_req = start_req;
        std::string cur_sym = start_sym;
        for (size_t depth = 0; depth < kModuleExportHopLimit; ++depth) {
            const std::string visit_key = cur_req.key + '\x1f' + cur_sym;
            if (!visited.insert(visit_key).second) {
                return false;
            }
            if (depth > 0 && names_.contains(cur_req.key)) {
                const size_t loaded_dep = names_.at(cur_req.key);
                if (active_.contains(loaded_dep)) {
                    return false;
                }
                const Unit& loaded_unit = *program_.units[loaded_dep];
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
                    RecordBypassedHop(importer, step.canon_path, step.hop_source_bytes);
                }
                out_req = std::move(cur_req);
                out_sym = std::move(cur_sym);
                return true;
            }
            const ExportSummary* sum = PeekExportSummary(cur_req);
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
                        ModuleExportRoute route;
                        route.from_module = trace[i].from_module;
                        route.symbol_name = trace[i].sym_name;
                        route.target_module = sum->module_name;
                        route.target_symbol = cur_sym;
                        for (size_t j = i; j < trace.size(); ++j) {
                            route.hops.push_back(trace[j].hop_meta);
                        }
                        discovered_export_routes_.insert_or_assign(
                            {route.from_module, route.symbol_name}, std::move(route));
                    }
                }
                for (const auto& step : trace) {
                    RecordBypassedHop(importer, step.canon_path, step.hop_source_bytes);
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
            if (!BuildRequestIfValid(sum->package_id, next_import_path, whole_mod_check)) {
                return false;
            }
            std::error_code ec;
            if (names_.contains(whole_mod_check.key) ||
                (!whole_mod_check.path.empty() && ProbePath(whole_mod_check.path, ec)) || ec) {
                // `pub import whole_module;` is invalid (E0110 module_reexport): fall back so the
                // normal loader emits that diagnostic from `cur_req`.
                return false;
            }
            const size_t dot = next_import_path.find_last_of('.');
            if (dot == std::string::npos) {
                return false;
            }
            Request next_req;
            if (!BuildRequestIfValid(sum->package_id, next_import_path.substr(0, dot),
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
    bool Follow(Unit& unit, const Import& import, Introduced& introduced,
                std::vector<Frame>& stack) {
        if (auto previous = introduced.find(import.alias); previous != introduced.end()) {
            Diagnostic diagnostic{"E0101",
                                  "import '" + ImportSpelling(import.path) +
                                      "' introduces conflicting name '" + import.alias +
                                      "'; use 'as Alias' or a qualified name",
                                  import.span, unit.source->locate(import.span)};
            diagnostic.related.push_back({unit.source->locate(previous->second.first),
                                          "conflicts with " + previous->second.second});
            unit.source->fail(std::move(diagnostic));
        }
        introduced.emplace(import.alias,
                           std::pair{import.span, "import '" + ImportSpelling(import.path) + "'"});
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
        auto selected = ResolveRequest(unit, import, import.path);
        std::string member;
        if (!selected.package_entry && !Available(unit, import, selected)) {
            const auto dot = import.path.find_last_of('.');
            if (dot != std::string::npos) {
                auto parent = ResolveRequest(unit, import, import.path.substr(0, dot));
                if (Available(unit, import, parent) || parent.package_entry) {
                    member = import.path.substr(dot + 1);
                    selected = std::move(parent);
                }
            }
        }
        if (!member.empty()) {
            Request routed_req;
            std::string routed_sym;
            if (ResolveExportRoute(unit, selected, member, routed_req, routed_sym)) {
                const size_t dependency = LoadUnit(unit, import, routed_req);
                if (active_.contains(dependency)) {
                    unit.source->fail("E0901",
                                      "cyclic module imports are not implemented: '" +
                                          ImportSpelling(import.path) + "'",
                                      import.span);
                }
                auto imported = ResolveSymbol(unit, import, dependency, routed_sym);
                unit.imported_symbols.emplace(import.alias, imported);
                unit.symbol_paths.emplace(import.path, std::move(imported));
                if (!complete_.contains(dependency)) {
                    stack.push_back(EnterUnit(dependency));
                }
                return false;
            }
        }
        const size_t dependency = LoadUnit(unit, import, selected);
        if (active_.contains(dependency)) {
            unit.source->fail("E0901",
                              "cyclic module imports are not implemented: '" +
                                  ImportSpelling(import.path) + "'",
                              import.span);
        }
        if (member.empty() && import.public_symbol) {
            const auto path = ImportSpelling(import.path);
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
        if (!member.empty() && !complete_.contains(dependency)) {
            const auto& imports = program_.units[dependency]->module.imports;
            if (std::any_of(imports.begin(), imports.end(),
                            [&](const Import& candidate) { return candidate.alias == member; })) {
                // The dependency binds `member` by an import: resolve its imports first.
                introduced.erase(import.alias);
                stack.push_back(EnterUnit(dependency));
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
            auto imported = ResolveSymbol(unit, import, dependency, member);
            unit.imported_symbols.emplace(import.alias, imported);
            unit.symbol_paths.emplace(import.path, std::move(imported));
        }
        if (!complete_.contains(dependency)) {
            stack.push_back(EnterUnit(dependency));
        }
        return false;
    }
    // A failed import leaves only its diagnostic (D201): the unit it loaded and the names
    // resolving to it go, so later imports of that module load it afresh.
    // An import that failed on a conflicting name never set it: the earlier import keeps it
    // (D223 first stays).
    void Forget(Unit& unit, const Import& import, size_t loaded, bool alias_taken) {
        if (!alias_taken) {
            unit.imports.erase(import.alias);
        }
        std::erase_if(names_, [&](const auto& entry) { return entry.second >= loaded; });
        program_.units.erase(program_.units.begin() + static_cast<ptrdiff_t>(loaded),
                            program_.units.end());
        snapshots_.Trim(program_.units.size());
    }
    void VisitImports(size_t root_index) {
        if (complete_.contains(root_index)) {
            return;
        }
        std::vector<Frame> stack;
        stack.push_back(EnterUnit(root_index));
        while (!stack.empty()) {
            PollCancellation(); // each module step (D212)
            auto& frame = stack.back();
            auto& unit = *program_.units[frame.index];
            if (frame.next == unit.module.imports.size()) {
                ResolveEmbeds(unit);
                active_.erase(frame.index);
                complete_.insert(frame.index);
                program_.order.push_back(frame.index);
                stack.pop_back();
                continue;
            }
            const auto& import = unit.module.imports[frame.next++];
            // One recovery per import (D201); `frame` may move when follow() queues a visit.
            const size_t loaded = program_.units.size();
            const bool alias_taken = unit.imports.contains(import.alias);
            const size_t frame_index = stack.size() - 1;
            bool followed = false, deferred = false;
            try {
                followed = recover(*unit.source, [&] {
                    deferred = Follow(unit, import, *frame.introduced, stack);
                });
            } catch (const Stop&) {
                if (!partial_) {
                    throw;
                }
            }
            if (!followed) {
                Forget(unit, import, loaded, alias_taken);
            } else if (deferred) {
                --stack[frame_index].next; // retried after the dependency's visit
            }
        }
    }

  public:
    void SkipBodies(const BodySkips* skips) {
        body_skips_ = skips;
    }
    void SetDeclOnlyStd(bool enabled) {
        decl_only_std_ = enabled;
    }
    void PrepareSnapshots(std::string_view label_override) {
        snapshots_.Start();
        root_pkg_label_override_ = std::string(label_override);
    }
    ModuleLoader(Source& entry, Module module, const fs::path& root, const SourcePlan* plan,
           const BuildConfig& build, const ModuleReuse& callbacks, LoadObserver& reports,
           SnapshotProvider& session, const SourceProvider* provider)
        : entry_(entry), root_(fs::canonical(root)), source_plan_(plan), reuse_(callbacks),
          observer_(reports), sources_(provider), snapshots_(session) {
        program_.build = build;
        program_.target = build.target;
        RecordProbe(InputProbe::Canonical, root, ProbePathBytes(this->root_));
        auto unit = std::make_unique<Unit>();
        unit->source = &entry;
        unit->module = std::move(module);
        std::optional<BuildConfig> package_build;
        SelectTarget(entry, unit->module,
                      program_.build.for_package(plan ? plan->entry_package : std::string_view{},
                                                package_build),
                      unit->inactive_spans);
        unit->shipped_std = ShippedStdEntry(unit->module.name);
        RefuseStdOnly(*unit);
        if (source_plan_) {
            const auto& package = source_plan_->packages.at(source_plan_->entry_package);
            if (package.entry.empty() || !EntryFile(package.entry) ||
                !EquivalentFiles(package.entry, fs::path(entry.path))) {
                entry.fail("E0005",
                           "source input does not match the explicitly resolved entry package",
                           {0, 0});
            }
            unit->package_id = source_plan_->entry_package;
            unit->module.name = unit->package_id + '.' + unit->module.name;
            names_[unit->package_id + "#entry"] = 0;
        }
        names_[unit->module.name] = 0;
        program_.units.push_back(std::move(unit));
    }
    // The path panics print for `unit`: relative to its module root with `/` separators, so a
    // binary does not embed the build machine's directories. Units of another package are
    // `<package label>/<path>` (name, name@version or identity). A source outside its root (a
    // package entry file) keeps its name.
    fs::path WeaklyCanonicalPath(const fs::path& path, std::error_code& error) {
        fs::path result;
        if (const auto found = weak_memo_.find(path); found != weak_memo_.end()) {
            result = found->second.value;
            error = found->second.error;
        } else {
            result = fs::weakly_canonical(path, error);
            weak_memo_.emplace(path, Answer<fs::path>{result, error}); // package roots repeat
        }
        RecordProbe(InputProbe::WeaklyCanonical, path, error ? std::string("!") : ProbePathBytes(result));
        return result;
    }
    std::string RuntimePath(const Unit& unit) {
        fs::path base = root_;
        std::string prefix;
        if (source_plan_) {
            base = source_plan_->packages.at(unit.package_id).source_root;
            if (unit.package_id != source_plan_->entry_package) {
                prefix = source_plan_->packages.at(unit.package_id).label + '/';
            } else if (!root_pkg_label_override_.empty()) {
                prefix = root_pkg_label_override_ + '/';
            }
        } else if (!root_pkg_label_override_.empty()) {
            prefix = root_pkg_label_override_ + '/';
        }
        std::error_code error;
        const auto path = WeaklyCanonicalPath(fs::path(unit.source->path), error);
        fs::path relative;
        if (!error) {
            relative = path.lexically_relative(WeaklyCanonicalPath(base, error));
        }
        if (error || relative.empty() || *relative.begin() == "..") {
            relative = fs::path(unit.source->path).filename();
        }
        return prefix + relative.generic_string();
    }
    // Every unit's diagnostics, once, in report order (D202). Loaded units start empty.
    void MergeDiagnostics(size_t entry_start) {
        std::vector<std::pair<const Source*, size_t>> loaded;
        loaded.reserve(program_.units.size());
        for (const auto& unit : program_.units) {
            loaded.emplace_back(unit->source, 0);
        }
        merge_diagnostics(entry_, entry_start, loaded);
    }
    // D779 hint: an open file of an unloaded sealed-method module answers before the disk
    // file (no load). Captured on every exit, a partial load (Stop) included.
    void CaptureStdOverlays() {
        if (StdRoot().empty()) {
            return;
        }
        for (const auto module : sealed_method_modules) {
            if (std::ranges::any_of(
                    program_.units, [&](const auto& unit) { return unit->module.name == module; })) {
                continue;
            }
            std::string relative(module);
            std::replace(relative.begin(), relative.end(), '.', '/');
            if (const auto* text = Overlay(StdRoot() / (relative + ".agni"))) {
                program_.std_overlays.emplace(module, *text);
            }
        }
    }
    // `partial`: return what loaded even after errors (LoadProgramPartial).
    Program Run(bool keep_partial = false) {
        partial_ = keep_partial;
        const size_t entry_start = entry_.diagnostics.size();
        // Total unknown until the walk ends; the entry unit is loaded already.
        const LoadProgress stage(observer_, program_.units.size());
        try {
            Prefetch();
            VisitImports(0);
            for (auto& unit : program_.units) {
                unit->runtime_path = RuntimePath(*unit);
            }
            CaptureStdOverlays();
        } catch (const Stop&) {
            CaptureStdOverlays();
            MergeDiagnostics(entry_start);
            if (partial_) {
                return std::move(program_);
            }
            throw;
        }
        MergeDiagnostics(entry_start);
        if (!partial_ && entry_.diagnostics.size() > entry_start) {
            throw Stop{};
        }
        snapshots_.Finish(program_, discovered_export_routes_);
        return std::move(program_);
    }
};
} // namespace

Program DiscoverModules(Source& entry, Module module, const fs::path& root,
                        const SourcePlan* plan, const BuildConfig& build,
                        const ModuleReuse& reuse, LoadObserver& observer,
                        SnapshotProvider& snapshots, const DiscoveryInputs& inputs) {
    ModuleLoader loader(entry, std::move(module), root, plan, build, reuse, observer, snapshots, inputs.sources);
    loader.SkipBodies(inputs.skips);
    loader.PrepareSnapshots(inputs.label_override);
    loader.SetDeclOnlyStd(inputs.decl_only_std);
    return loader.Run(inputs.keep_partial);
}

} // namespace crux
