#include "driver/FileCheck.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <expected>
#include <filesystem>
#include <string>
#include <unordered_set>

#include "analysis/PassReport.hpp"
#include "base/Digest.hpp"
#include "base/Hash.hpp"
#include "borrow/Check.hpp"
#include "borrow/Facts.hpp"
#include "cache/InstanceVerdict.hpp"
#include "cache/StdlibCache.hpp"
#include "cache/Summary.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "diagnostics/Recovery.hpp"
#include "driver/FilePlan.hpp"
#include "driver/FileRequest.hpp"
#include "driver/FileSession.hpp"
#include "driver/LinkDemands.hpp"
#include "driver/ModuleLoad.hpp"
#include "driver/PartitionStrategy.hpp"
#include "driver/PinningReport.hpp"
#include "driver/SnapshotPlan.hpp"
#include "ffi/CHeader.hpp"
#include "model/BodySummaries.hpp"
#include "model/Function.hpp"
#include "model/Interface.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"
#include "noop.hpp"
#include "platform/Environment.hpp"
#include "platform/Files.hpp"
#include "progress.hpp"
#include "support/json_escape/JsonEscape.hpp"
#include "sema/body/RunStats.hpp"
#include "sema/CheckProgram.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"
#include "transform/AsyncTransform.hpp"
namespace Agni {
namespace {
namespace fs = std::filesystem;
// Test-only (R3d.5): one JSON line per borrow fact, `{"kind":"move"|"loan",
// ...}`, byte spans.
void WriteBorrowFacts(const std::string& path, const BorrowFacts& facts,
                      Source& source) {
  const auto span = [](Span s) {
    return "[" + std::to_string(s.m_Start) + "," + std::to_string(s.m_End) + "]";
  };
  std::string text;
  for (const auto& move : facts.m_Moves) {
    text += "{\"kind\":\"move\",\"file\":" + Agni::Support::JsonString(move.m_Source->m_Path) +
            ",\"site\":" + span(move.m_Site) + ",\"value\":" + span(move.m_Value) +
            ",\"certain\":" + (move.m_Certain ? "true" : "false") + "}\n";
  }
  for (const auto& loan : facts.m_Loans) {
    text += "{\"kind\":\"loan\",\"file\":" + Agni::Support::JsonString(loan.m_Source->m_Path) +
            ",\"taken\":" + span(loan.m_Taken) +
            ",\"mut\":" + (loan.m_Mut ? "true" : "false") +
            ",\"live\":" + std::to_string(loan.m_Live.size()) + "}\n";
  }
  if (auto wr = TryWriteWholeFile(path, text); !wr) {
    RecordFailure(source, Diagnostic{"E9000", wr.error(), {0, 0},
                                     source.Locate({0, 0})});
  }
}

void RestoreInstanceVerdicts(const FileRequest& file_request,
                             const FilePlan& file_plan, Program& program,
                             const BodySummaries* summaries) {
  const auto recheck_env =
      TryEnvironmentValue("AGNI_INTERNAL_RECHECK_INSTANCES");
  const auto recheck_val =
      (recheck_env && *recheck_env) ? **recheck_env : std::string{};
  if (summaries && summaries->m_Read && InstanceVerdictCacheEnabled() &&
      recheck_val != "fault" && !program.m_Units.empty()) {
    if (const auto dir = InstanceVerdictCacheDirectory()) {
      const bool wp = file_plan.optimize && GetO2Cgus() == O2Cgus::kWhole;
      const bool cui =
          file_request.opt_level >= 2 && GetO2Cgus() == O2Cgus::kModule;
      const bool recheck = !recheck_val.empty();
      const Digest slot_key = ComputeInstanceVerdictSlotKey(
          summaries->m_Secret, program, wp, cui, recheck);
      const fs::path iver_file = *dir / (ToHex(slot_key) + ".iver");
      if (auto prev = ReadInstanceVerdictCache(summaries->m_Secret, iver_file,
                                               k_InstanceVerdictMaxBytes);
          prev && DigestEqual(prev->m_SlotKey, slot_key)) {
        std::unordered_set<std::string> passed_verdict_keys;
        passed_verdict_keys.reserve(prev->m_Entries.size());
        for (const auto& ve : prev->m_Entries) {
          if (ve.m_Passed && ve.m_VerdictKey != Digest{} &&
              ve.m_TemplateDigest != Digest{} && ve.m_LayoutDigest != Digest{} &&
              ve.m_ImplDigest != Digest{} && ve.m_ConstDigest != Digest{}) {
            passed_verdict_keys.emplace(
                reinterpret_cast<const char*>(ve.m_VerdictKey.data()),
                ve.m_VerdictKey.size());
          }
        }
        program.m_VerifiedInstanceVerdicts.reserve(prev->m_Entries.size());
        for (const auto& verdict_entry : prev->m_Entries) {
          if (!verdict_entry.m_Passed || verdict_entry.m_VerdictKey == Digest{} ||
              verdict_entry.m_TemplateDigest == Digest{} ||
              verdict_entry.m_LayoutDigest == Digest{} ||
              verdict_entry.m_ImplDigest == Digest{} ||
              verdict_entry.m_ConstDigest == Digest{}) {
            continue;
          }
          const bool deps_ok = std::ranges::all_of(
              verdict_entry.m_DepKeys, [&](const Digest& dk) {
                return passed_verdict_keys.contains(std::string(
                    reinterpret_cast<const char*>(dk.data()), dk.size()));
              });
          if (!deps_ok) {
            continue;
          }
          program.m_VerifiedInstanceVerdicts.emplace(
              verdict_entry.m_InstanceId, Program::VerifiedInstanceVerdict{
                                             verdict_entry.m_VerdictKey,
                                             verdict_entry.m_TemplateDigest,
                                             verdict_entry.m_LayoutDigest,
                                             verdict_entry.m_ImplDigest,
                                             verdict_entry.m_ConstDigest,
                                             true,
                                             verdict_entry.m_IsAsync,
                                         });
        }
      }
    }
  }
}
void RecordBodyWork(Timings& timings, const BodyCheckRunStats& bstats) {
  timings.counters.parallel_body_tasks = bstats.m_Tasks;
  timings.counters.parallel_body_workers = bstats.m_Workers;
  timings.counters.parallel_body_fallbacks = bstats.m_Fallbacks;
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
  timings.measure("resolve_and_typecheck",
                  [&] { Check(program, is_exec, &body_stats, &report); });
  if (HasThreadBail()) {
    stopped = true;
    ClearThreadBail();
  }
  if (stopped) {
    RecordBodyWork(timings, body_stats);
    if (!((modules.std_hydrated_units > 0 || modules.pkg_hydrated_units > 0) &&
          program.m_SnapshotReclaimFailed)) {
      if (summaries && summaries->m_Stale) {
        return std::unexpected(SummaryStale{});
      }
      SetThreadBail(ThreadBailKind::Stop);
      return {};
    }
  }
  if (summaries && summaries->m_Stale) {
    return std::unexpected(SummaryStale{});
  }
  if ((modules.std_hydrated_units > 0 || modules.pkg_hydrated_units > 0) &&
      program.m_SnapshotReclaimFailed) {
    modules.ReloadFromSource(session, file_plan, snapshots, summaries, program);
    if (HasThreadBail() || program.m_Units.empty()) {
      RecordBodyWork(timings, body_stats);
      return {};
    }
    ClearThreadBail();
    timings.measure("resolve_and_typecheck",
                    [&] { Check(program, is_exec, &body_stats, &report); });
    if (summaries && summaries->m_Stale) {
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
      program.m_Units.size() > total_hydrated
          ? (program.m_Units.size() - total_hydrated)
          : 0;
  return {};
}

CHeader LibraryHeader(const FileRequest& file_request,
                      const FilePlan& file_plan, Source& source,
                      const Program& program, bool syntax_failed) {
  if (!file_plan.library || syntax_failed) return {};
  // RF2.a1 (D-C379): one root, one artifact kind; a library has no entry shim.
  for (const auto& f : program.m_Units[0]->m_Module.m_Functions) {
    if (f.m_Name == "main") {
      RecordFailure(
          source,
          Diagnostic{"E0005",
                     "a --lib root must not define fn main (one root builds "
                     "one artifact: drop main or build an executable)",
                     f.m_Span, source.Locate(f.m_Span)});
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
      CheckBorrows(program, timings.counters.borrow_work, false, nullptr,
                    &report);
      return;
    }
    BorrowFacts facts;
    CheckBorrows(program, timings.counters.borrow_work, false, &facts,
                  &report);
    WriteBorrowFacts(*facts_file, facts, source);
  });
  if (HasThreadBail() || !source.m_Diagnostics.empty()) {
    return {};
  }
  if (const auto collected = CollectConsumedSurfaces(program); !collected) {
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
  AsyncTransform(program, false, report.m_Work);
  if (HasThreadBail() || !source.m_Diagnostics.empty()) {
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
      snapshots.std_cache->Enabled() && program.m_PhasesComplete &&
      program.m_BorrowsChecked && !program.m_Units.empty() &&
      !program.m_Units[0]->m_ShippedStd) {
    std::size_t total_std = 0;
    for (std::size_t i = 1; i < program.m_Units.size(); ++i) {
      if (program.m_Units[i]->m_ShippedStd) {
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
  if (HasThreadBail() || program.m_Units.empty()) {
    return {};
  }
  auto& active = session.active;
  auto& checks = session.checks;
  active = "types";
  program.m_LibraryBuild = file_plan.library;
  program.m_ExecutableBuild = options.executable;
  RestoreInstanceVerdicts(session.file_request, file_plan, program, summaries);
  if (const auto types_ok = CheckTypes(session, file_plan, modules, snapshots,
                                       program, summaries, options.executable);
      !types_ok) {
    return std::unexpected(types_ok.error());
  }
  if (HasThreadBail()) {
    return {};
  }
  CHeader header;
  WithMergedDiagnostics(session.source, program.m_Units, [&] {
    header = LibraryHeader(session.file_request, file_plan, session.source,
                           program, options.syntax_failed);
  });
  if (HasThreadBail() ||
      (!session.source.m_Diagnostics.empty() && !options.syntax_failed)) {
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
  if (HasThreadBail() || !session.source.m_Diagnostics.empty()) {
    return {};
  }
  PublishCheckedStd(modules, snapshots, program, session.timings);
  checks[active] = "passed";
  active.clear();
  return header;
}
}  // namespace Agni
