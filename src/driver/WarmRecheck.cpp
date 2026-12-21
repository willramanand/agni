#include "driver/WarmRecheck.hpp"

#include <algorithm>
#include <cstddef>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "analysis/PassReport.hpp"
#include "analysis/ModuleAdmission.hpp"
#include "analysis/Recheck.hpp"
#include "analysis_session.hpp"
#include "backend/IrFailure.hpp"
#include "base/concurrency/WorkerLimits.hpp"
#include "base/Hash.hpp"
#include "borrow/Check.hpp"
#include "cache/CguKeys.hpp"
#include "cache/Products.hpp"
#include "daemon.hpp"
#include "daemon/DaemonCache.hpp"
#include "daemon/WarmProgram.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "diagnostics/Recovery.hpp"
#include "driver/BuildIdentity.hpp"
#include "driver/FilePlan.hpp"
#include "driver/FileRequest.hpp"
#include "driver/FileSession.hpp"
#include "driver/PartitionStrategy.hpp"
#include "driver/PinningReport.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"
#include "noop.hpp"
#include "partition/CodegenUnits.hpp"
#include "platform/Environment.hpp"
#include "progress.hpp"
#include "source/PackagePlan.hpp"
#include "source/SourceFile.hpp"
#include "source/SourceLimits.hpp"
#include "source/Span.hpp"
#include "support/Fingerprint.hpp"
#include "syntax/Lexer.hpp"
#include "syntax/Parser.hpp"
#include "target.hpp"
#include "transform/AsyncTransform.hpp"

namespace Agni {
namespace fs = std::filesystem;
namespace {
bool Eligible(const FileRequest& file_request, const FilePlan& file_plan,
              const Module& module, RecheckOptions options) {
  const bool root_has_async =
      std::any_of(module.m_Functions.begin(), module.m_Functions.end(),
                  [](const Function& f) { return f.m_AsyncFunction; });
  const bool root_has_conds =
      !module.m_TargetConditions.empty() || !module.m_ConditionBlocks.empty() ||
      std::any_of(
          module.m_Imports.begin(), module.m_Imports.end(),
          [](const Import& imp) { return !imp.m_TargetConditions.empty(); });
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
         [&] {
           const auto env = TryEnvironmentValue("AGNI_INTERNAL_BORROW_FACTS");
           return !env || !*env;
         }() &&
         module.m_Embeds.empty() && !root_has_async && !root_has_conds;
}

std::string BuildWarmKey(const FileRequest& file_request,
                         const FilePlan& file_plan,
                         const BuildIdentity& build_identity,
                         const Source& source) {
  Hasher kh;
  kh.Update("agni-warm-program-4\n");
  const auto add_field = [&](std::string_view v) {
    kh.Update(std::to_string(v.size())).Update(":").Update(v).Update("\n");
  };
  add_field(file_plan.backend_key);
  add_field(source.m_Path);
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
  add_field(file_plan.source_plan ? file_plan.source_plan->m_Identity
                                  : std::string());
  add_field(file_request.command);
  add_field(std::to_string(build_identity.request.borrow_work_scale));
  add_field(std::to_string(ErrorLimit()));
  add_field(file_plan.option);
  add_field(O2CgusName(GetO2Cgus()));
  add_field(GetInstancePlacement() == InstancePlacement::Owned ? "owned"
                                                                : "copies");
  add_field(file_plan.debug_name);
  add_field(file_plan.remap_text);
  add_field(file_request.trace_resources ? "1" : "0");
  add_field(file_plan.sanitize_key);
  add_field(file_plan.unsafe_checks_key);
  add_field(file_plan.lto_key);
  std::error_code cache_ec;
  const auto abs_cache = fs::absolute(file_request.cache_root, cache_ec);
  add_field(
      (cache_ec ? file_request.cache_root : abs_cache)
          .lexically_normal()
          .string());
  const auto std_cache_env = TryAgniEnv("STD_CACHE");
  add_field((std_cache_env && *std_cache_env) ? **std_cache_env : "");
  const auto sum_env = TryEnvironmentValue("AGNI_INTERNAL_SUMMARIES");
  add_field((sum_env && *sum_env) ? **sum_env : "");
  const auto small_env = TryEnvironmentValue("AGNI_INTERNAL_BORROW_SMALL");
  add_field((small_env && *small_env) ? **small_env : "");
  add_field(file_plan.dev_shared_deps_active ? "dev_shared_deps=1"
                                             : "dev_shared_deps=0");
  return kh.GetHexDigest();
}

void AppendNonRootWarnings(Source& root_src, const WarmProgramEntry& entry) {
  for (std::size_t i = 1; i < entry.m_UnitWarnings.size(); ++i) {
    if (!entry.m_UnitWarnings[i].empty()) {
      root_src.m_Warnings.insert(root_src.m_Warnings.end(),
                               entry.m_UnitWarnings[i].begin(),
                               entry.m_UnitWarnings[i].end());
    }
  }
  if (!entry.m_ExtraNonRootWarnings.empty()) {
    root_src.m_Warnings.insert(root_src.m_Warnings.end(),
                             entry.m_ExtraNonRootWarnings.begin(),
                             entry.m_ExtraNonRootWarnings.end());
  }
}

void ReturnWarmCandidate(std::unique_ptr<WarmProgramEntry>& cand,
                         bool root_was_installed) {
  if (!cand || !cand->m_Program || !cand->m_RootSource ||
      cand->m_Program->m_Units.empty() || cand->m_Program->m_PartitionMutatedAsync ||
      cand->m_Program->m_InstancesForgotten || cand->m_Program->m_ReclaimFailed ||
      cand->m_Program->m_SnapshotReclaimFailed) {
    cand.reset();
    return;
  }
  if (!root_was_installed && !cand->m_RootStubbed &&
      !cand->m_Program->m_PhasesComplete) {
    cand.reset();
    return;
  }
  for (std::size_t i = 1; i < cand->m_Program->m_Units.size(); ++i) {
    if (!cand->m_Program->m_Units[i]->m_Source->m_Diagnostics.empty()) {
      cand.reset();
      return;
    }
  }
  if (root_was_installed) {
    ForgetRootChecking(*cand->m_Program);
    if (cand->m_Program->m_InstancesForgotten || cand->m_Program->m_ReclaimFailed ||
        cand->m_Program->m_SnapshotReclaimFailed) {
      cand.reset();
      return;
    }
    auto& root_unit = *cand->m_Program->m_Units[0];
    Module clean_stub;
    clean_stub.m_Name = std::move(root_unit.m_Module.m_Name);
    clean_stub.m_Imports = std::move(root_unit.m_Module.m_Imports);
    root_unit.m_Module = std::move(clean_stub);
    root_unit.m_InactiveSpans.clear();
    root_unit.m_ImplicitImportUses.clear();
    root_unit.m_Source = cand->m_RootSource.get();
    cand->m_RootStubbed = true;
  } else {
    cand->m_Program->m_Units[0]->m_Source = cand->m_RootSource.get();
  }
  cand->m_Program->m_BodySummaries = nullptr;
  DaemonStoreWarmProgram(std::move(cand));
}

}  // namespace

bool UnitHasSkippedBody(const Unit& u) {
  return std::any_of(u.m_Module.m_Functions.begin(), u.m_Module.m_Functions.end(),
                     [](const Function& f) { return f.m_SummarySkipped; });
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
  auto candidate = DaemonTakeWarmProgram(warm.key);
  if (!candidate) return warm;
  const std::size_t val_workers =
      file_request.jobs ? file_request.jobs : DefaultWorkers(64);
  WarmProgramDiff diff;
  bool blocker_clear = true;
  timings.measure("load_modules", [&] {
    if (DaemonDiffWarmProgram(*candidate, source, SourceSizeLimit(),
                              val_workers, diff) &&
        diff.m_RootDirty) {
      blocker_clear =
          root_blocker(*candidate->m_Program, module, file_plan.source_plan.get(),
                       source.m_Text.size())
              .empty();
    }
  });
  if (diff.m_Usable) {
    for (const auto& [u, st, ref_ns] : diff.m_RefreshedStamps) {
      if (u >= 1 && u - 1 < candidate->m_NonRootStamps.size()) {
        candidate->m_NonRootStamps[u - 1].m_Stat = st;
        candidate->m_NonRootStamps[u - 1].m_StoredAtNs = ref_ns;
      }
    }
    if (candidate->m_UnitWarnings.size() != candidate->m_Program->m_Units.size()) {
      candidate->m_UnitWarnings.resize(candidate->m_Program->m_Units.size());
    }
    if (diff.m_RootDirty && !blocker_clear) {
      // Non-root units & probes remain valid; only the root's
      // imports/name/budgets differed. Keep the untouched warm baseline for the
      // next request.
      ReturnWarmCandidate(candidate, false);
    } else if (!diff.m_RootDirty && diff.m_DirtyNonRoot.empty()) {
      // Zero units changed (e.g. repeated `agni check` or `touch` on non-root).
      candidate->m_Program->m_Units[0]->m_Source = &source;
      checks["syntax"] = "passed";
      checks["types"] = "passed";
      checks["ownership"] = "passed";
      active.clear();
      timings.counters.modules_checked = 0;
      source.m_Warnings = candidate->m_UnitWarnings[0];
      AppendNonRootWarnings(source, *candidate);
      warm.cached = std::move(candidate);
      warm.reused = true;
      DaemonNoteCacheHit();
    } else {
      // Phase 7A: If any non-root user units changed, attempt isolated
      // plain-body recheck first (preserves clean baseline on
      // syntax/interface/check error!).
      bool non_root_ok = true;
      std::vector<std::size_t> checked_non_root;
      if (!diff.m_DirtyNonRoot.empty()) {
        candidate->m_Program->m_Units[0]->m_Source = &source;
        std::vector<DirtyUnitInput> dirty_inputs;
        dirty_inputs.reserve(diff.m_DirtyNonRoot.size());
        for (auto& d : diff.m_DirtyNonRoot) {
          DirtyUnitInput inp;
          inp.m_UnitIndex = d.m_UnitIndex;
          inp.m_SourceText = std::move(d.m_SourceText);
          if (d.m_Stat.m_FileIdLo != 0 || d.m_Stat.m_FileIdHi != 0) {
            inp.m_ReadStat = d.m_Stat;
          }
          dirty_inputs.push_back(std::move(inp));
        }
        double nr_resolve_ms = 0.0;
        double nr_borrow_ms = 0.0;
        const auto report = progress::CurrentPassReport();
        const auto nr = RecheckNonRootBodies(
            *candidate->m_Program, dirty_inputs, options.executable,
            timings.counters.borrow_work, &nr_resolve_ms, &nr_borrow_ms,
            &report);
        if (nr.m_SyntaxOrCheckError) {
          if (diff.m_RootDirty) {
            // Both root and non-root changed: fall back cleanly so full
            // check produces exact `--no-daemon` diagnostics & phase order
            // while preserving the rolled-back warm baseline in cache.
            source.m_Diagnostics.clear();
            ReturnWarmCandidate(candidate, false);
            non_root_ok = false;
          } else {
            // Dirty non-root unit had a type/borrow error; diagnostics are
            // in `source.diagnostics` and `candidate->program` was rolled
            // back!
            checks["syntax"] = "passed";
            if (nr.m_FailedInBorrow) {
              checks["types"] = "passed";
              active = "ownership";
            } else {
              active = "types";
            }
            ReturnWarmCandidate(candidate, false);
            return warm;
          }
        } else if (!nr.m_Applied || nr.m_FallbackFull) {
          // Declaration/interface/side-effect change or syntax error: keep
          // the untouched warm baseline in cache and fall back to full check.
          ReturnWarmCandidate(candidate, false);
          non_root_ok = false;
        } else {
          timings.stages["resolve_and_typecheck"] += nr_resolve_ms;
          timings.stages["reference_loans"] += nr_borrow_ms;
          checked_non_root = nr.m_CheckedUnits;
          for (const std::size_t u : checked_non_root) {
            candidate->m_UnitWarnings[u] =
                candidate->m_Program->m_Units[u]->m_Source->m_Warnings;
            if (u < candidate->m_UnitHadSkippedBodies.size() &&
                !UnitHasSkippedBody(*candidate->m_Program->m_Units[u])) {
              candidate->m_UnitHadSkippedBodies[u] = 0;
            }
          }
        }
      }

      if (non_root_ok && !diff.m_RootDirty) {
        // Pure non-root plain-body hit: root (`units[0]`) did NOT change!
        checks["syntax"] = "passed";
        checks["types"] = "passed";
        checks["ownership"] = "passed";
        active.clear();
        timings.counters.modules_checked = checked_non_root.size();
        source.m_Warnings = candidate->m_UnitWarnings[0];
        AppendNonRootWarnings(source, *candidate);
        warm.dirty_units = std::move(checked_non_root);
        warm.cached = std::move(candidate);
        warm.reused = true;
        DaemonNoteCacheHit();
      } else if (non_root_ok && diff.m_RootDirty) {
        // If non-root units were also updated, refresh their stamps & caches so
        // `ReturnWarmCandidate` remains consistent if root recheck fails.
        bool stamps_ok = true;
        for (const std::size_t u : checked_non_root) {
          if (u >= 1 && u - 1 < candidate->m_NonRootStamps.size()) {
            if (!DaemonCaptureSingleWarmStamp(
                    *candidate->m_Program->m_Units[u], SourceSizeLimit(),
                    candidate->m_NonRootStamps[u - 1])) {
              stamps_ok = false;
            }
          }
          if (u < candidate->m_UnitInputs.size()) {
            candidate->m_UnitInputs[u] = UnitInputDigest(
                *candidate->m_Program, u, &timings.counters.bytes_hashed);
          }
          if (u < candidate->m_SourceFingerprints.size()) {
            candidate->m_SourceFingerprints[u] =
                Fingerprint(candidate->m_Program->m_Units[u]->m_Source->m_Text);
          }
          if (u < candidate->m_SourceDigests.size()) {
            candidate->m_SourceDigests[u] = ProductDigest(
                candidate->m_Secret, candidate->m_Program->m_Units[u]->m_Source->m_Text);
          }
        }
        checks["syntax"] = "passed";
        active = "types";
        std::vector<Span> inactive;
        bool root_installed = false;
        bool needs_full = false;
        bool stopped = false;
        ClearThreadBail();
          // Run prepare_root BEFORE forget_root_checking so an invalid
          // `@target::...` error in root leaves `candidate->program`
          // completely untouched!
          prepare_root(source, module, file_plan.source_plan.get(),
                       file_plan.build, inactive);
          if (HasThreadBail()) {
            stopped = true;
          } else {
            ForgetRootChecking(*candidate->m_Program);
            install_root(*candidate->m_Program, source, std::move(module),
                         std::move(inactive));
            root_installed = true;
            if (!RefuseStdOnly(*candidate->m_Program->m_Units[0])) {
              stopped = true;
            } else {
              const auto report = progress::CurrentPassReport();
              timings.measure("resolve_and_typecheck", [&] {
                RecheckRoot(*candidate->m_Program, options.executable,
                             needs_full, &report);
              });
            }
          }
        if (HasThreadBail()) {
          stopped = true;
          ClearThreadBail();
        }
        bool non_root_diag = false;
        for (std::size_t i = 1; i < candidate->m_Program->m_Units.size(); ++i) {
          if (!candidate->m_Program->m_Units[i]->m_Source->m_Diagnostics.empty()) {
            non_root_diag = true;
            break;
          }
        }
        const bool hit_budget =
            std::any_of(source.m_Diagnostics.begin(), source.m_Diagnostics.end(),
                        [](const Diagnostic& d) { return d.m_Code == "E0002"; });
        if (candidate->m_Program->m_SnapshotReclaimFailed) {
          needs_full = true;
        }
        if (stopped && !needs_full && !non_root_diag && !hit_budget) {
          if (stamps_ok) {
            ReturnWarmCandidate(candidate, root_installed);
          }
          return warm;
        }
        if (!stopped && !needs_full && !non_root_diag && !hit_budget) {
          checks["types"] = "passed";
          active = "ownership";
          bool ownership_failed = false;
          ClearThreadBail();
            const auto report = progress::CurrentPassReport();
            timings.measure("reference_loans", [&] {
              CheckBorrows(*candidate->m_Program, timings.counters.borrow_work,
                            true, nullptr, &report);
            });
            if (HasThreadBail() || !source.m_Diagnostics.empty()) {
              ownership_failed = true;
            } else if (!ReportPinning(*candidate->m_Program, source)) {
              if (stamps_ok) {
                ReturnWarmCandidate(candidate, true);
              }
              return warm;
            } else {
              AsyncTransform(*candidate->m_Program, true, report.m_Work);
              if (HasThreadBail() || !source.m_Diagnostics.empty()) {
                ownership_failed = true;
              }
            }
          if (ownership_failed) {
            if (stamps_ok) {
              ReturnWarmCandidate(candidate, true);
            }
            SetThreadBail(ThreadBailKind::Stop);
            return warm;
          }
          checks["ownership"] = "passed";
          active.clear();
          candidate->m_RootStubbed = false;
          candidate->m_UnitWarnings[0] = source.m_Warnings;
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
          DaemonNoteCacheHit();
        } else {
          // Fall back cleanly to a full load + check from the freshly parsed
          // root.
          source.m_Diagnostics.clear();
          source.m_Warnings.clear();
          checks["types"] = "not_run";
          active = "syntax";
          candidate.reset();
          auto fresh_tokens = Lex(source);
          module = Parse(source, fresh_tokens);
        }
      }
    }
  }

  return warm;
}
}  // namespace Agni
