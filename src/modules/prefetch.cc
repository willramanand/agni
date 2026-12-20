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

#include "analysis/module_admission.h"
#include "base/cancellation.h"
#include "base/concurrency/worker_limits.h"
#include "base/concurrency/worker_pool.h"
#include "base/file_metadata.h"
#include "diagnostics/stop.h"
#include "model/ast.h"
#include "model/declarations.h"
#include "model/module.h"
#include "model/program.h"
#include "model/type.h"
#include "model/unit.h"
#include "modules/candidate.h"
#include "modules/load_observer.h"
#include "modules/loader.h"
#include "modules/snapshot_provider.h"
#include "platform/environment.h"
#include "platform/file_stat.h"
#include "platform/files.h"
#include "source/body_skips.h"
#include "source/export_route.h"
#include "source/module_lookup.h"
#include "source/package_plan.h"
#include "source/source_file.h"
#include "source/source_limits.h"
#include "source/span.h"
#include "support/stage_timer.h"
#include "syntax/parser.h"
#include "syntax/selection.h"

namespace crux::modules_internal {

void ModuleLoader::GuessCandidates(const std::string& package,
                                   const std::string& name,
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

void ModuleLoader::GuessImports(const Module& module,
                                const std::string& package,
                                std::vector<ModuleCandidate>& out) const {
  for (const auto& import : module.imports) {
    if (import.path == Type::string_view_path ||
        import.path == Type::cstr_path || import.path == Type::wstr_path) {
      continue;
    }
    GuessCandidates(package, import.path, out);
    if (const auto dot = import.path.find_last_of('.');
        dot != std::string::npos) {
      GuessCandidates(package, import.path.substr(0, dot),
                      out);  // `import m::Item;`
    }
  }
}

void ModuleLoader::Fetch(Fetched& fetched) const {
  const auto& path = fetched.candidate.path;
  // Test hook (P2 b6): AGNI_INTERNAL_PREFETCH_FAULT=<file name> throws from
  // this guess's task, so test_prefetch_fault_refetches shows the walk asks the
  // filesystem itself.
  static const auto kFault = EnvironmentValue("AGNI_INTERNAL_PREFETCH_FAULT");
  if (kFault && path.filename().string() == *kFault) {
    throw std::runtime_error("AGNI_INTERNAL_PREFETCH_FAULT");
  }
  if (snapshots_.enabled) {
    fs::path canonical;
    FileStatMeta snap_stat{};
    if (snapshots_.Read(fetched.candidate.is_std, fetched.candidate.package,
                        path,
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
    fetched.exists_error
        .clear();  // as fs::exists(path, error): a missing file is no error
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
                        fetched.canonical,
                        {fetched.source, fetched.module, fetched.inactive_spans,
                         fetched.fixups, snap_stat, fetched.snapshot_stale})) {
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
      return;  // the walk reads it again and reports
    }
    fetched.source = std::make_unique<Source>(
        Source{fetched.canonical.string(), std::move(read.text), {}});
  }
  bool ast_reused = false;
  const bool decl_only = decl_only_std_ && fetched.candidate.is_std;
  std::vector<Span> used_skips;
  try {
    ast_reused = reuse_.decode(body_skips_, fetched.canonical, cached,
                               *fetched.source, fetched.module);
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

void ModuleLoader::KeepFetched(Fetched& fetched) {
  const auto& path = fetched.candidate.path;
  exists_memo_.try_emplace(path,
                           Answer<bool>{fetched.exists, fetched.exists_error});
  if (fetched.exists_error || !fetched.exists) {
    return;
  }
  regular_memo_.try_emplace(
      path, Answer<bool>{fetched.regular, fetched.regular_error});
  if (fetched.regular_error || !fetched.regular) {
    return;
  }
  canonical_memo_.try_emplace(
      path, Answer<fs::path>{fetched.canonical, fetched.canonical_error});
  if (fetched.canonical_error) {
    return;
  }
  weak_memo_.try_emplace(fetched.canonical,
                         Answer<fs::path>{fetched.weak, fetched.weak_error});
  if (fetched.entry_equivalent) {
    equivalent_memo_.try_emplace(
        {fetched.canonical,
         source_plan_->packages.at(fetched.candidate.package).entry},
        *fetched.entry_equivalent);
  }
  if (fetched.snapshot_stale) {
    snapshots_.MarkStale();
  }
  if (!fetched.parsed) {
    if (fetched.source) {
      ReleaseSource(*fetched.source);  // the worker threw mid-parse
    }
    return;
  }
  if (prefetched_.contains(fetched.source->path)) {
    ReleaseSource(
        *fetched.source);  // a second guess of one file (case variant)
    return;
  }
  auto key = fetched.source->path;
  prefetched_.emplace(
      std::move(key),
      Parsed{std::move(fetched.source), std::move(fetched.module),
             fetched.read_stat, fetched.stopped, fetched.from_snapshot,
             std::move(fetched.inactive_spans), std::move(fetched.fixups),
             fetched.from_snapshot, fetched.candidate.package});
}

void ModuleLoader::Prefetch() {
  if (sources_ || partial_) {
    return;
  }
  size_t workers = FrontendWorkers(SIZE_MAX);
  if (workers <= 1) {
    return;
  }
  StageTimer scope(observer_.Timings(), "load_modules.prefetch");
  (void)
      StdRoot();  // its one-time init on this thread, not raced by the workers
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
  static const auto kFault = EnvironmentValue("AGNI_INTERNAL_PREFETCH_FAULT");
  std::set<fs::path> seen;
  std::set<fs::path> full_wanted;
  std::unordered_map<std::string, std::set<std::string>> symbol_wanted;
  std::set<fs::path> missing_dirs;
  std::vector<ModuleCandidate> wave;
  const auto definitely_absent_by_dir =
      [&](const fs::path& candidate_path) -> bool {
    // Keep long/edge paths and fault-hooked filenames on the direct fs::status
    // path so OS filename errors and AGNI_INTERNAL_PREFETCH_FAULT behave
    // identically.
    if (candidate_path.native().size() >= 240) {
      return false;
    }
    const fs::path file = candidate_path.filename();
    if (file.empty() || file.native().size() >= 200) {
      return false;
    }
    if (kFault && file.string() == *kFault) {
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
        for (const fs::directory_iterator end; !ec && dit != end;
             dit.increment(ec)) {
          listing.names.insert(dit->path().filename());
        }
        listing.failed = static_cast<bool>(ec);
      }
    }
    return !listing.failed && !listing.names.contains(file);
  };
  const auto enqueue_snapshot_deps = [&](const fs::path& seed_path,
                                         const std::string& package,
                                         bool is_std_seed) {
    if (snapshots_.enabled) {
      snapshots_.EnqueueDependencies(seed_path, package, is_std_seed, seen,
                                     wave);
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
  const auto queue_single_import = [&](const Import& import,
                                       const std::string& package,
                                       bool filter_exports) {
    if (import.path == Type::string_view_path ||
        import.path == Type::cstr_path || import.path == Type::wstr_path) {
      return;
    }
    std::vector<ModuleCandidate> found;
    GuessCandidates(package, import.path, found);
    for (auto& candidate : found) {
      enqueue_candidate(std::move(candidate), true, {});
    }
    if (const auto dot = import.path.find_last_of('.');
        dot != std::string::npos) {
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
        enqueue_candidate(
            std::move(candidate), !filter_exports,
            filter_exports ? std::string_view(sym_name) : std::string_view{});
      }
    }
  };
  const auto queue = [&](const Module& module, const std::string& package,
                         bool filter_exports) {
    for (const auto& import : module.imports) {
      queue_single_import(import, package, filter_exports);
    }
  };
  const auto module_declares_symbol = [](const Module& mod,
                                         const std::string& sym) -> bool {
    auto has = [&](const auto& decls) {
      return std::ranges::any_of(decls,
                                 [&](const auto& d) { return d.name == sym; });
    };
    return has(mod.structures) || has(mod.enumerations) || has(mod.functions) ||
           has(mod.constants) || has(mod.aliases) || has(mod.interfaces) ||
           std::ranges::any_of(mod.globals, [&](const auto& g) {
             return g.is_static && g.name == sym;
           });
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
    // A task that throws (out of memory) leaves its guess unanswered, and
    // RunPool skips the indexes after it: `answered` marks the guesses that
    // really finished, and KeepFetched() memoizes only those, so the walk asks
    // the filesystem about the rest.
    if (fetched.size() == 1) {
      try {
        Fetch(fetched[0]);
        fetched[0].answered = true;
      } catch (...) {  // NOLINT(bugprone-empty-catch): leave answered=false so
                       // the walk refetches on the main thread.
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
          ReleaseSource(*item.source);  // the worker threw mid-parse
        }
        continue;
      }
      if (item.parsed && !item.stopped) {
        if (full_wanted.contains(item.candidate.path)) {
          queue(item.module, item.candidate.package, !item.candidate.is_std);
        } else if (const auto it =
                       symbol_wanted.find(item.candidate.path.string());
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

}  // namespace crux::modules_internal
