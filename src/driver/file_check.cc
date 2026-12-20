#include "driver/file_check.h"

#include <algorithm>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <expected>
#include <filesystem>
#include <string>
#include <unordered_set>

#include "analysis/PassReport.hpp"
#include "base/digest.h"
#include "base/hash.h"
#include "borrow/check.h"
#include "borrow/facts.h"
#include "cache/instance_verdict.h"
#include "cache/stdlib_cache.h"
#include "cache/summary.h"
#include "diagnostics/diagnostic.h"
#include "diagnostics/recovery.h"
#if defined(__cpp_exceptions)
#include "diagnostics/stop.h"
#endif
#include "driver/file_plan.h"
#include "driver/file_request.h"
#include "driver/file_session.h"
#include "driver/link_demands.h"
#include "driver/module_load.h"
#include "driver/partition_strategy.h"
#include "driver/pinning_report.h"
#include "driver/snapshot_plan.h"
#include "ffi/c_header.h"
#include "model/body_summaries.h"
#include "model/function.h"
#include "model/interface.h"
#include "model/module.h"
#include "model/program.h"
#include "model/unit.h"
#include "noop.hpp"
#include "platform/environment.h"
#include "platform/files.h"
#include "progress.hpp"
#include "support/json_escape/JsonEscape.hpp"
#include "sema/body/run_stats.h"
#include "sema/check_program.h"
#include "source/source_file.h"
#include "source/span.h"
#include "transform/async_transform.h"
namespace crux {
namespace {
namespace fs = std::filesystem;
// Test-only (R3d.5): one JSON line per borrow fact, `{"kind":"move"|"loan",
// ...}`, byte spans.
void WriteBorrowFacts(const std::string& path, const BorrowFacts& facts,
                      Source& source) {
  const auto span = [](Span s) {
    return "[" + std::to_string(s.start) + "," + std::to_string(s.end) + "]";
  };
  std::string text;
  for (const auto& move : facts.moves) {
    text += "{\"kind\":\"move\",\"file\":" + Agni::Support::JsonString(move.source->path) +
            ",\"site\":" + span(move.site) + ",\"value\":" + span(move.value) +
            ",\"certain\":" + (move.certain ? "true" : "false") + "}\n";
  }
  for (const auto& loan : facts.loans) {
    text += "{\"kind\":\"loan\",\"file\":" + Agni::Support::JsonString(loan.source->path) +
            ",\"taken\":" + span(loan.taken) +
            ",\"mut\":" + (loan.mut ? "true" : "false") +
            ",\"live\":" + std::to_string(loan.live.size()) + "}\n";
  }
  if (auto wr = TryWriteWholeFile(path, text); !wr) {
    RecordFailure(source, Diagnostic{"E9000", wr.error(), {0, 0},
                                     source.locate({0, 0})});
  }
}

void RestoreInstanceVerdicts(const FileRequest& file_request,
                             const FilePlan& file_plan, Program& program,
                             const BodySummaries* summaries) {
  const auto recheck_env =
      TryEnvironmentValue("AGNI_INTERNAL_RECHECK_INSTANCES");
  const auto recheck_val =
      (recheck_env && *recheck_env) ? **recheck_env : std::string{};
  if (summaries && summaries->read && InstanceVerdictCacheEnabled() &&
      recheck_val != "fault" && !program.units.empty()) {
    if (const auto dir = InstanceVerdictCacheDirectory()) {
      const bool wp = file_plan.optimize && GetO2Cgus() == O2Cgus::kWhole;
      const bool cui =
          file_request.opt_level >= 2 && GetO2Cgus() == O2Cgus::kModule;
      const bool recheck = !recheck_val.empty();
      const Digest slot_key = ComputeInstanceVerdictSlotKey(
          summaries->secret, program, wp, cui, recheck);
      const fs::path iver_file = *dir / (ToHex(slot_key) + ".iver");
      if (auto prev = ReadInstanceVerdictCache(summaries->secret, iver_file,
                                               kInstanceVerdictMaxBytes);
          prev && DigestEqual(prev->slot_key, slot_key)) {
        std::unordered_set<std::string> passed_verdict_keys;
        passed_verdict_keys.reserve(prev->entries.size());
        for (const auto& ve : prev->entries) {
          if (ve.passed && ve.verdict_key != Digest{} &&
              ve.template_digest != Digest{} && ve.layout_digest != Digest{} &&
              ve.impl_digest != Digest{} && ve.const_digest != Digest{}) {
            passed_verdict_keys.emplace(
                reinterpret_cast<const char*>(ve.verdict_key.data()),
                ve.verdict_key.size());
          }
        }
        program.verified_instance_verdicts.reserve(prev->entries.size());
        for (const auto& verdict_entry : prev->entries) {
          if (!verdict_entry.passed || verdict_entry.verdict_key == Digest{} ||
              verdict_entry.template_digest == Digest{} ||
              verdict_entry.layout_digest == Digest{} ||
              verdict_entry.impl_digest == Digest{} ||
              verdict_entry.const_digest == Digest{}) {
            continue;
          }
          const bool deps_ok = std::ranges::all_of(
              verdict_entry.dep_keys, [&](const Digest& dk) {
                return passed_verdict_keys.contains(std::string(
                    reinterpret_cast<const char*>(dk.data()), dk.size()));
              });
          if (!deps_ok) {
            continue;
          }
          program.verified_instance_verdicts.emplace(
              verdict_entry.instance_id, Program::VerifiedInstanceVerdict{
                                             verdict_entry.verdict_key,
                                             verdict_entry.template_digest,
                                             verdict_entry.layout_digest,
                                             verdict_entry.impl_digest,
                                             verdict_entry.const_digest,
                                             true,
                                             verdict_entry.is_async,
                                         });
        }
      }
    }
  }
}
void RecordBodyWork(Timings& timings, const BodyCheckRunStats& bstats) {
  timings.counters.parallel_body_tasks = bstats.tasks;
  timings.counters.parallel_body_workers = bstats.workers;
  timings.counters.parallel_body_fallbacks = bstats.fallbacks;
}

[[nodiscard]] std::expected<void, SummaryStale> CheckTypes(
    FileSession& session, const FilePlan& file_plan, ModuleLoad& modules,
    SnapshotPlan& snapshots, Program& program, BodySummaries* summaries,
    bool is_exec) {
  auto& timings = session.timings;
  BodyCheckRunStats body_stats;
  const auto report = progress::CurrentPassReport();
  bool stopped = false;
  ClearThreadBail();
#if defined(__cpp_exceptions)
  // Wave R6g-final: auto-eliminated under -fno-exceptions.
  try {
    timings.measure("resolve_and_typecheck",
                    [&] { check(program, is_exec, &body_stats, &report); });
  } catch (const Stop&) {
    stopped = true;
  }
#else
  timings.measure("resolve_and_typecheck",
                  [&] { check(program, is_exec, &body_stats, &report); });
#endif
  if (HasThreadBail()) {
    stopped = true;
    ClearThreadBail();
  }
  if (stopped) {
    RecordBodyWork(timings, body_stats);
    if (!((modules.std_hydrated_units > 0 || modules.pkg_hydrated_units > 0) &&
          program.snapshot_reclaim_failed)) {
      if (summaries && summaries->stale) {
        return std::unexpected(SummaryStale{});
      }
      SetThreadBail(ThreadBailKind::kStop);
      return {};
    }
  }
  if (summaries && summaries->stale) {
    return std::unexpected(SummaryStale{});
  }
  if ((modules.std_hydrated_units > 0 || modules.pkg_hydrated_units > 0) &&
      program.snapshot_reclaim_failed) {
    modules.ReloadFromSource(session, file_plan, snapshots, summaries, program);
    if (HasThreadBail() || program.units.empty()) {
      RecordBodyWork(timings, body_stats);
      return {};
    }
    ClearThreadBail();
    timings.measure("resolve_and_typecheck",
                    [&] { check(program, is_exec, &body_stats, &report); });
    if (summaries && summaries->stale) {
      ClearThreadBail();
      return std::unexpected(SummaryStale{});
    }
    if (HasThreadBail()) {
      RecordBodyWork(timings, body_stats);
      return {};
    }
  }
  RecordBodyWork(timings, body_stats);
  const std::size_t total_hydrated =
      modules.std_hydrated_units + modules.pkg_hydrated_units;
  timings.counters.modules_checked =
      program.units.size() > total_hydrated
          ? (program.units.size() - total_hydrated)
          : 0;
  return {};
}

CHeader LibraryHeader(const FileRequest& file_request,
                      const FilePlan& file_plan, Source& source,
                      const Program& program, bool syntax_failed) {
  if (!file_plan.library || syntax_failed) return {};
  // RF2.a1 (D-C379): one root, one artifact kind; a library has no entry shim.
  for (const auto& f : program.units[0]->module.functions) {
    if (f.name == "main") {
      RecordFailure(
          source,
          Diagnostic{"E0005",
                     "a --lib root must not define fn main (one root builds "
                     "one artifact: drop main or build an executable)",
                     f.span, source.locate(f.span)});
      return {};
    }
  }
  // RF2.b1 (D-C382): generated from the checked program; written after the
  // link.
  if (!file_request.header_path.empty()) {
    return GenerateCHeader(program,
                           {file_request.header_path.filename().string(),
                            file_request.library_kind == "shared"});
  }

  return {};
}

[[nodiscard]] std::expected<void, SummaryStale> CheckOwnership(
    Program& program, Source& source, Timings& timings) {
  const auto report = progress::CurrentPassReport();
  timings.measure("reference_loans", [&] {
    // Test-only (R3d.5 contract test): AGNI_INTERNAL_BORROW_FACTS=<file> writes
    // the borrow facts (borrow/facts.h) as JSON lines, also when the check
    // fails.
    const auto facts_env = TryEnvironmentValue("AGNI_INTERNAL_BORROW_FACTS");
    const auto facts_file =
        facts_env ? *facts_env : std::optional<std::string>{};
    ClearThreadBail();
    if (!facts_file) {
      check_borrows(program, timings.counters.borrow_work, false, nullptr,
                    &report);
      return;
    }
    BorrowFacts facts;
    check_borrows(program, timings.counters.borrow_work, false, &facts,
                  &report);
    WriteBorrowFacts(*facts_file, facts, source);
  });
  if (HasThreadBail() || !source.diagnostics.empty()) {
    return {};
  }
  if (const auto collected = collect_consumed_surfaces(program); !collected) {
    std::fprintf(stderr, "internal error: %s\n", collected.error().c_str());
    std::fflush(stderr);
    std::abort();
  }
  if (const auto verified = VerifyPostBorrowSurfaces(program); !verified) {
    return std::unexpected(SummaryStale{});
  }
  // R9 step 4: the async state-machine layout needs the checked, borrow-checked
  // bodies.
  if (!ReportPinning(program, source)) {
    return {};
  }
  async_transform(program, false, report.m_Work);
  if (HasThreadBail() || !source.diagnostics.empty()) {
    return {};
  }
  if (!ValidateDeclaredLinkLibraries(program)) {
    return {};
  }
  return {};
}

void PublishCheckedStd(const ModuleLoad& modules, SnapshotPlan& snapshots,
                       Program& program, Timings& timings) {
  // Phase 8A: best-effort atomic publish/merge of checked `shipped_std` units
  // into
  // `<std_cache>/snapshot/<ctx_key>.cxmod` whenever any `shipped_std` unit was
  // checked fresh (zero write cost when all imported stdlib units hit the
  // snapshot!).
  if (snapshots.std_snapshot_want && !modules.decl_only_std &&
      !snapshots.std_root_canon.empty() && snapshots.std_cache &&
      snapshots.std_cache->Enabled() && program.phases_complete &&
      program.borrows_checked && !program.units.empty() &&
      !program.units[0]->shipped_std) {
    std::size_t total_std = 0;
    for (std::size_t i = 1; i < program.units.size(); ++i) {
      if (program.units[i]->shipped_std) {
        ++total_std;
      }
    }
    if (total_std > modules.std_hydrated_units) {
      timings.measure("std_snapshot_write", [&] {
        snapshots.std_cache->PublishSnapshot(snapshots.std_snap_key,
                                             snapshots.std_snap_ctx_digest,
                                             program, snapshots.std_root_canon);
      });
    }
  }
}
}  // namespace

std::expected<CHeader, SummaryStale> CheckFileProgram(
    FileSession& session, const FilePlan& file_plan, ModuleLoad& modules,
    SnapshotPlan& snapshots, Program& program, BodySummaries* summaries,
    FileCheckOptions options) {
  if (HasThreadBail() || program.units.empty()) {
    return {};
  }
  auto& active = session.active;
  auto& checks = session.checks;
  active = "types";
  program.library_build = file_plan.library;
  program.executable_build = options.executable;
  RestoreInstanceVerdicts(session.file_request, file_plan, program, summaries);
  if (const auto types_ok = CheckTypes(session, file_plan, modules, snapshots,
                                       program, summaries, options.executable);
      !types_ok) {
    return std::unexpected(types_ok.error());
  }
  if (HasThreadBail()) {
    return {};
  }
  auto header = LibraryHeader(session.file_request, file_plan, session.source,
                              program, options.syntax_failed);
  if (!session.source.diagnostics.empty() && !options.syntax_failed) {
    return {};
  }
  if (options.syntax_failed) {
    // Types covered only what parsed: `partial` (a type error there makes it
    // `failed`, above); an incomplete file is never borrow-checked or lowered
    // (D227, D267).
    checks[active] = "partial";
    active.clear();
    return {};
  }
  checks[active] = "passed";
  active = "ownership";

  if (const auto ownership_ok =
          CheckOwnership(program, session.source, session.timings);
      !ownership_ok) {
    return std::unexpected(ownership_ok.error());
  }
  if (HasThreadBail() || !session.source.diagnostics.empty()) {
    return {};
  }
  PublishCheckedStd(modules, snapshots, program, session.timings);
  checks[active] = "passed";
  active.clear();
  return header;
}
}  // namespace crux
