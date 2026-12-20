#include "driver/warm_recheck.h"

#include <algorithm>
#include <cstddef>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "analysis/recheck.h"
#include "analysis_session.hpp"
#include "backend/ir_failure.h"
#include "borrow/check.h"
#include "build_cache.hpp"
#include "codegen/cgu.hpp"
#include "codegen/pool.hpp"
#include "daemon.hpp"
#include "daemon_cache.hpp"
#include "diagnostics/diagnostic.h"
#include "diagnostics/stop.h"
#include "driver/build_identity.h"
#include "driver/file_plan.h"
#include "driver/file_request.h"
#include "driver/file_session.h"
#include "driver/pinning_report.h"
#include "hash.hpp"
#include "model/declarations.h"
#include "model/function.h"
#include "model/module.h"
#include "model/program.h"
#include "model/unit.h"
#include "modules/source_plan.h"
#include "noop.hpp"
#include "platform/environment.h"
#include "sema/check_program.h"
#include "source/source_file.h"
#include "source/source_limits.h"
#include "source/span.h"
#include "support/fingerprint.h"
#include "syntax/lexer.h"
#include "syntax/parser.h"
#include "target.hpp"
#include "transform/async_transform.h"

namespace crux {
namespace fs = std::filesystem;
namespace {
bool Eligible(const FileRequest& file_request, const FilePlan& file_plan,
              const Module& module, RecheckOptions options) {
  const bool root_has_async =
      std::any_of(module.functions.begin(), module.functions.end(),
                  [](const Function& f) { return f.async_function; });
  const bool root_has_conds =
      !module.target_conditions.empty() || !module.condition_blocks.empty() ||
      std::any_of(
          module.imports.begin(), module.imports.end(),
          [](const Import& imp) { return !imp.target_conditions.empty(); });
  return daemon_is_server_process() &&
         (file_request.command == "build" || file_request.command == "check") &&
         !options.syntax_failed && !file_request.no_incremental &&
         !options.retry && options.fault == IrFault::None &&
         !file_plan.library && !file_request.test_build &&
         !file_request.bench_build && !file_request.emit_llvm &&
         !file_request.emit_obj && file_request.layout_path.empty() &&
         !file_request.lint_check && !file_request.doc_check &&
         !file_request.check_conventions && !file_request.doc_command &&
         !file_plan.fuzzer && file_request.panic_gate.entries.empty() &&
         file_request.panic_gate.allowlist_path.empty() &&
         file_request.test_modules_path.empty() &&
         !EnvironmentValue("AGNI_INTERNAL_BORROW_FACTS") &&
         module.embeds.empty() && !root_has_async && !root_has_conds;
}

std::string BuildWarmKey(const FileRequest& file_request,
                         const FilePlan& file_plan,
                         const BuildIdentity& build_identity,
                         const Source& source) {
  Hasher kh;
  kh.update("agni-warm-program-4\n");
  const auto add_field = [&](std::string_view v) {
    kh.update(std::to_string(v.size())).update(":").update(v).update("\n");
  };
  add_field(file_plan.backend_key);
  add_field(source.path);
  add_field(file_request.module_root.string());
  add_field(file_request.std_root.string());
  add_field(file_plan.selected->name);
  add_field(target_description_json(*file_plan.selected));
  add_field(build_conditions_key(file_plan.build));
  std::string profiles_key;
  for (const auto& p : file_plan.build.profiles) {
    profiles_key += p;
    profiles_key += ',';
  }
  add_field(profiles_key);
  add_field(file_plan.build.resolved_cpu);
  add_field(file_plan.build.resolved_features);
  add_field(file_plan.source_plan ? file_plan.source_plan->identity
                                  : std::string());
  add_field(file_request.command);
  add_field(std::to_string(build_identity.request.borrow_work_scale));
  add_field(std::to_string(error_limit()));
  add_field(file_plan.option);
  add_field(o2_cgus_name(o2_cgus()));
  add_field(instance_placement() == InstancePlacement::owned ? "owned"
                                                             : "copies");
  add_field(file_plan.debug_name);
  add_field(file_plan.remap_text);
  add_field(file_request.trace_resources ? "1" : "0");
  add_field(file_plan.sanitize_key);
  add_field(file_plan.unsafe_checks_key);
  add_field(file_plan.lto_key);
  add_field(fs::absolute(file_request.cache_root).lexically_normal().string());
  add_field(AgniEnv("STD_CACHE").value_or(""));
  add_field(EnvironmentValue("AGNI_INTERNAL_SUMMARIES").value_or(""));
  add_field(EnvironmentValue("AGNI_INTERNAL_BORROW_SMALL").value_or(""));
  add_field(file_plan.dev_shared_deps_active ? "dev_shared_deps=1"
                                             : "dev_shared_deps=0");
  return kh.hex_digest();
}

void AppendNonRootWarnings(Source& root_src, const WarmProgramEntry& entry) {
  for (std::size_t i = 1; i < entry.unit_warnings.size(); ++i) {
    if (!entry.unit_warnings[i].empty()) {
      root_src.warnings.insert(root_src.warnings.end(),
                               entry.unit_warnings[i].begin(),
                               entry.unit_warnings[i].end());
    }
  }
  if (!entry.extra_non_root_warnings.empty()) {
    root_src.warnings.insert(root_src.warnings.end(),
                             entry.extra_non_root_warnings.begin(),
                             entry.extra_non_root_warnings.end());
  }
}

void ReturnWarmCandidate(std::unique_ptr<WarmProgramEntry>& cand,
                         bool root_was_installed) {
  if (!cand || !cand->program || !cand->root_source ||
      cand->program->units.empty() || cand->program->partition_mutated_async ||
      cand->program->instances_forgotten || cand->program->reclaim_failed ||
      cand->program->snapshot_reclaim_failed) {
    cand.reset();
    return;
  }
  if (!root_was_installed && !cand->root_stubbed &&
      !cand->program->phases_complete) {
    cand.reset();
    return;
  }
  for (std::size_t i = 1; i < cand->program->units.size(); ++i) {
    if (!cand->program->units[i]->source->diagnostics.empty()) {
      cand.reset();
      return;
    }
  }
  try {
    if (root_was_installed) {
      forget_root_checking(*cand->program);
      if (cand->program->instances_forgotten || cand->program->reclaim_failed ||
          cand->program->snapshot_reclaim_failed) {
        cand.reset();
        return;
      }
      auto& root_unit = *cand->program->units[0];
      Module clean_stub;
      clean_stub.name = std::move(root_unit.module.name);
      clean_stub.imports = std::move(root_unit.module.imports);
      root_unit.module = std::move(clean_stub);
      root_unit.inactive_spans.clear();
      root_unit.implicit_import_uses.clear();
      root_unit.source = cand->root_source.get();
      cand->root_stubbed = true;
    } else {
      cand->program->units[0]->source = cand->root_source.get();
    }
    cand->program->body_summaries = nullptr;
    daemon_store_warm_program(std::move(cand));
  } catch (...) {
    cand.reset();
  }
}

}  // namespace

void CaptureUnitWarnings(const Program& prog, const Source& root_src,
                         std::vector<std::vector<Diagnostic>>& out_units,
                         std::vector<Diagnostic>& out_extra) {
  const std::size_t n = prog.units.size();
  out_units.assign(n, {});
  out_extra.clear();
  std::unordered_map<std::string, std::size_t> unit_order;
  unit_order.reserve(n);
  for (std::size_t i = 0; i < n; ++i) {
    unit_order.emplace(prog.units[i]->source->path, i);
  }
  for (const auto& w : root_src.warnings) {
    if (!w.location || w.location->file == root_src.path) {
      if (n > 0) {
        out_units[0].push_back(w);
      }
    } else {
      const auto it = unit_order.find(w.location->file);
      if (it != unit_order.end()) {
        out_units[it->second].push_back(w);
      } else {
        out_extra.push_back(w);
      }
    }
  }
  for (std::size_t i = 1; i < n; ++i) {
    for (const auto& w : prog.units[i]->source->warnings) {
      out_units[i].push_back(w);
    }
  }
}

bool UnitHasSkippedBody(const Unit& u) {
  return std::any_of(u.module.functions.begin(), u.module.functions.end(),
                     [](const Function& f) { return f.summary_skipped; });
}

// Phase 4A + 6B + 7A: Attempt daemon warm incremental recheck against a cached
// checked Program for root-only edits, ANY user non-root plain-body edits, or
// zero-dirty rechecks. On any root or non-root error BEFORE `partition()`,
// scrub/roll back partial state and return the clean baseline to
// `WarmProgramCache` so `edit -> error -> fix` stays warm
// (`modules_checked == 1`).

WarmRecheck TryWarmRecheck(FileSession& session, const FilePlan& file_plan,
                           const BuildIdentity& build_identity, Module& module,
                           RecheckOptions options) {
  const auto& file_request = session.file_request;
  auto& source = session.source;
  auto& active = session.active;
  auto& checks = session.checks;
  auto& timings = session.timings;
  WarmRecheck warm;
  warm.eligible = Eligible(file_request, file_plan, module, options);
  if (!warm.eligible) return warm;
  warm.key = BuildWarmKey(file_request, file_plan, build_identity, source);
  auto candidate = daemon_take_warm_program(warm.key);
  if (!candidate) return warm;
  const std::size_t val_workers =
      file_request.jobs ? file_request.jobs : default_workers(64);
  WarmProgramDiff diff;
  bool blocker_clear = true;
  timings.measure("load_modules", [&] {
    if (daemon_diff_warm_program(*candidate, source, source_size_limit(),
                                 val_workers, diff) &&
        diff.root_dirty) {
      blocker_clear =
          root_blocker(*candidate->program, module, file_plan.source_plan.get(),
                       source.text.size())
              .empty();
    }
  });
  if (diff.usable) {
    for (const auto& [u, st, ref_ns] : diff.refreshed_stamps) {
      if (u >= 1 && u - 1 < candidate->non_root_stamps.size()) {
        candidate->non_root_stamps[u - 1].stat = st;
        candidate->non_root_stamps[u - 1].stored_at_ns = ref_ns;
      }
    }
    if (candidate->unit_warnings.size() != candidate->program->units.size()) {
      candidate->unit_warnings.resize(candidate->program->units.size());
    }
    if (diff.root_dirty && !blocker_clear) {
      // Non-root units & probes remain valid; only the root's
      // imports/name/budgets differed. Keep the untouched warm baseline for the
      // next request.
      ReturnWarmCandidate(candidate, false);
    } else if (!diff.root_dirty && diff.dirty_non_root.empty()) {
      // Zero units changed (e.g. repeated `agni check` or `touch` on non-root).
      candidate->program->units[0]->source = &source;
      checks["syntax"] = "passed";
      checks["types"] = "passed";
      checks["ownership"] = "passed";
      active.clear();
      timings.counters.modules_checked = 0;
      source.warnings = candidate->unit_warnings[0];
      AppendNonRootWarnings(source, *candidate);
      warm.cached = std::move(candidate);
      warm.reused = true;
      daemon_note_cache_hit();
    } else {
      // Phase 7A: If any non-root user units changed, attempt isolated
      // plain-body recheck first (preserves clean baseline on
      // syntax/interface/check error!).
      bool non_root_ok = true;
      std::vector<std::size_t> checked_non_root;
      if (!diff.dirty_non_root.empty()) {
        candidate->program->units[0]->source = &source;
        std::vector<DirtyUnitInput> dirty_inputs;
        dirty_inputs.reserve(diff.dirty_non_root.size());
        for (auto& d : diff.dirty_non_root) {
          DirtyUnitInput inp;
          inp.unit_index = d.unit_index;
          inp.source_text = std::move(d.source_text);
          if (d.stat.file_id_lo != 0 || d.stat.file_id_hi != 0) {
            inp.read_stat = d.stat;
          }
          dirty_inputs.push_back(std::move(inp));
        }
        double nr_resolve_ms = 0.0;
        double nr_borrow_ms = 0.0;
        const auto nr = recheck_non_root_bodies(
            *candidate->program, dirty_inputs, options.executable,
            timings.counters.borrow_work, &nr_resolve_ms, &nr_borrow_ms);
        if (nr.syntax_or_check_error) {
          if (diff.root_dirty) {
            // Both root and non-root changed: fall back cleanly so full
            // check produces exact `--no-daemon` diagnostics & phase order
            // while preserving the rolled-back warm baseline in cache.
            source.diagnostics.clear();
            ReturnWarmCandidate(candidate, false);
            non_root_ok = false;
          } else {
            // Dirty non-root unit had a type/borrow error; diagnostics are
            // in `source.diagnostics` and `candidate->program` was rolled
            // back!
            checks["syntax"] = "passed";
            if (nr.failed_in_borrow) {
              checks["types"] = "passed";
              active = "ownership";
            } else {
              active = "types";
            }
            ReturnWarmCandidate(candidate, false);
            throw Stop{};
          }
        } else if (!nr.applied || nr.fallback_full) {
          // Declaration/interface/side-effect change or syntax error: keep
          // the untouched warm baseline in cache and fall back to full check.
          ReturnWarmCandidate(candidate, false);
          non_root_ok = false;
        } else {
          timings.stages["resolve_and_typecheck"] += nr_resolve_ms;
          timings.stages["reference_loans"] += nr_borrow_ms;
          checked_non_root = nr.checked_units;
          for (const std::size_t u : checked_non_root) {
            candidate->unit_warnings[u] =
                candidate->program->units[u]->source->warnings;
            if (u < candidate->unit_had_skipped_bodies.size() &&
                !UnitHasSkippedBody(*candidate->program->units[u])) {
              candidate->unit_had_skipped_bodies[u] = 0;
            }
          }
        }
      }

      if (non_root_ok && !diff.root_dirty) {
        // Pure non-root plain-body hit: root (`units[0]`) did NOT change!
        checks["syntax"] = "passed";
        checks["types"] = "passed";
        checks["ownership"] = "passed";
        active.clear();
        timings.counters.modules_checked = checked_non_root.size();
        source.warnings = candidate->unit_warnings[0];
        AppendNonRootWarnings(source, *candidate);
        warm.dirty_units = std::move(checked_non_root);
        warm.cached = std::move(candidate);
        warm.reused = true;
        daemon_note_cache_hit();
      } else if (non_root_ok && diff.root_dirty) {
        // If non-root units were also updated, refresh their stamps & caches so
        // `ReturnWarmCandidate` remains consistent if root recheck fails.
        bool stamps_ok = true;
        for (const std::size_t u : checked_non_root) {
          if (u >= 1 && u - 1 < candidate->non_root_stamps.size()) {
            if (!daemon_capture_single_warm_stamp(
                    *candidate->program->units[u], source_size_limit(),
                    candidate->non_root_stamps[u - 1])) {
              stamps_ok = false;
            }
          }
          if (u < candidate->unit_inputs.size()) {
            candidate->unit_inputs[u] = unit_input_digest(
                *candidate->program, u, &timings.counters.bytes_hashed);
          }
          if (u < candidate->source_fingerprints.size()) {
            candidate->source_fingerprints[u] =
                fingerprint(candidate->program->units[u]->source->text);
          }
          if (u < candidate->source_digests.size()) {
            candidate->source_digests[u] = product_digest(
                candidate->secret, candidate->program->units[u]->source->text);
          }
        }
        checks["syntax"] = "passed";
        active = "types";
        std::vector<Span> inactive;
        bool root_installed = false;
        bool needs_full = false;
        bool stopped = false;
        try {
          // Run prepare_root BEFORE forget_root_checking so an invalid
          // `@target::...` error in root leaves `candidate->program`
          // completely untouched!
          prepare_root(source, module, file_plan.source_plan.get(),
                       file_plan.build, inactive);
          forget_root_checking(*candidate->program);
          install_root(*candidate->program, source, std::move(module),
                       std::move(inactive));
          root_installed = true;
          refuse_std_only(*candidate->program->units[0]);
          timings.measure("resolve_and_typecheck", [&] {
            recheck_root(*candidate->program, options.executable, needs_full);
          });
        } catch (const Stop&) {
          stopped = true;
        }
        bool non_root_diag = false;
        for (std::size_t i = 1; i < candidate->program->units.size(); ++i) {
          if (!candidate->program->units[i]->source->diagnostics.empty()) {
            non_root_diag = true;
            break;
          }
        }
        const bool hit_budget =
            std::any_of(source.diagnostics.begin(), source.diagnostics.end(),
                        [](const Diagnostic& d) { return d.code == "E0002"; });
        if (candidate->program->snapshot_reclaim_failed) {
          needs_full = true;
        }
        if (stopped && !needs_full && !non_root_diag && !hit_budget) {
          if (stamps_ok) {
            ReturnWarmCandidate(candidate, root_installed);
          }
          throw Stop{};
        }
        if (!stopped && !needs_full && !non_root_diag && !hit_budget) {
          checks["types"] = "passed";
          active = "ownership";
          try {
            timings.measure("reference_loans", [&] {
              check_borrows(*candidate->program, timings.counters.borrow_work,
                            true);
            });
            ReportPinning(*candidate->program, source);
            async_transform(*candidate->program, true);
          } catch (const Stop&) {
            if (stamps_ok) {
              ReturnWarmCandidate(candidate, true);
            }
            throw;
          }
          checks["ownership"] = "passed";
          active.clear();
          candidate->root_stubbed = false;
          candidate->unit_warnings[0] = source.warnings;
          AppendNonRootWarnings(source, *candidate);
          warm.root_dirty = true;
          warm.dirty_units.push_back(0);
          warm.dirty_units.insert(warm.dirty_units.end(),
                                  checked_non_root.begin(),
                                  checked_non_root.end());
          timings.counters.modules_checked = warm.dirty_units.size();
          warm.cached = std::move(candidate);
          warm.reused = true;
          module = Module{};
          daemon_note_cache_hit();
        } else {
          // Fall back cleanly to a full load + check from the freshly parsed
          // root.
          source.diagnostics.clear();
          source.warnings.clear();
          checks["types"] = "not_run";
          active = "syntax";
          candidate.reset();
          auto fresh_tokens = lex(source);
          module = parse(source, fresh_tokens);
        }
      }
    }
  }

  return warm;
}
}  // namespace crux
