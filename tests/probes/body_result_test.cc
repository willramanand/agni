#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "base/concurrency/WorkerLimits.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "model/BodyEffects.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"
#include "platform/Environment.hpp"
#include "sema/body/Dispatch.hpp"
#include "sema/body/InstanceRequest.hpp"
#include "sema/body/Merge.hpp"
#include "sema/body/Result.hpp"
#include "sema/body/TaskPlan.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"

namespace Agni {
namespace {

void Require(bool cond, const std::string& msg) {
  if (!cond) {
    std::fprintf(stderr, "FAIL: %s\n", msg.c_str());
    std::exit(1);
  }
}

struct BuiltFixture {
  std::vector<std::unique_ptr<Source>> sources;
  Program program;
};

BuiltFixture MakeProgram() {
  BuiltFixture fix;
  for (size_t ui = 0; ui < 4; ++ui) {
    auto src = std::make_unique<Source>(Source{
        "unit_" + std::to_string(ui) + ".agni",
        "module u" + std::to_string(ui) + ";\nfn dummy() {}\n",
        {},
    });
    if (!src->TryValidate()) {
      std::abort();
    }
    auto unit = std::make_unique<Unit>();
    unit->m_Storage = std::move(src);
    unit->m_Source = unit->m_Storage.get();
    unit->m_Module.m_Name = "u" + std::to_string(ui);
    if (ui == 1) {
      unit->m_SnapshotHydrated = true;  // must be skipped by PlanBodyTasks
    }
    for (size_t fi = 0; fi < 5; ++fi) {
      Function fn;
      fn.m_Name = "fn_" + std::to_string(ui) + "_" + std::to_string(fi);
      fn.m_LinkName = unit->m_Module.m_Name + "::" + fn.m_Name;
      if (ui == 0 && fi == 1) {
        fn.m_SummarySkipped = true;
      }
      if (ui == 2 && fi == 3) {
        fn.m_Poisoned = true;
      }
      unit->m_Module.m_Functions.push_back(std::move(fn));
    }
    auto sm = std::make_unique<Function>();
    sm->m_Name = "synth_" + std::to_string(ui);
    sm->m_LinkName = unit->m_Module.m_Name + "::" + sm->m_Name;
    unit->m_Module.m_SynthesizedMethods.push_back(std::move(sm));
    fix.program.m_Units.push_back(std::move(unit));
  }
  return fix;
}

std::string SnapshotState(
    const Program& p, const BodyMergeStats& stats,
    const std::vector<std::pair<size_t, std::string>>& instances,
    const std::vector<std::string>& effects) {
  std::string out;
  out += "stats=" + std::to_string(stats.m_TasksMerged) + "," +
         std::to_string(stats.m_StoppedCount) + "," +
         std::to_string(stats.m_DiagnosticsMerged) + "," +
         std::to_string(stats.m_WarningsMerged) + "," +
         std::to_string(stats.m_UniqueInstancesCommitted) + "," +
         std::to_string(stats.m_DuplicateInstancesDeduped) + "," +
         std::to_string(stats.m_ClosuresCommitted) + "," +
         std::to_string(stats.m_AsyncPollsCommitted) + "," +
         std::to_string(stats.m_EffectsMerged) + "," +
         std::to_string(stats.m_Telemetry.m_BodiesChecked) + "," +
         std::to_string(stats.m_Telemetry.m_BorrowRuns) + "," +
         std::to_string(stats.m_Telemetry.m_BorrowWork) + "\n";

  for (size_t ui = 0; ui < p.m_Units.size(); ++ui) {
    const auto& u = *p.m_Units[ui];
    for (const auto& d : u.m_Source->m_Diagnostics) {
      out += "D|" + std::to_string(ui) + "|" + std::to_string(d.m_Sequence) +
             "|" + d.m_Code + "|" + d.m_Message + "\n";
    }
    for (const auto& w : u.m_Source->m_Warnings) {
      out += "W|" + std::to_string(ui) + "|" + std::to_string(w.m_Sequence) +
             "|" + w.m_Code + "|" + w.m_Message + "\n";
    }
    for (size_t fi = 0; fi < u.m_Module.m_Functions.size(); ++fi) {
      const auto& f = u.m_Module.m_Functions[fi];
      if (!f.m_ReplacesParameters.empty()) {
        out += "L|" + std::to_string(ui) + "|" + std::to_string(fi) + "|";
        for (bool b : f.m_ReplacesParameters) {
          out.push_back(b ? '1' : '0');
        }
        out += '\n';
      }
    }
  }
  for (const auto& [owner_u, key] : instances) {
    out += "I|" + std::to_string(owner_u) + "|" + key + "\n";
  }
  for (const auto& e : effects) {
    out += "E|" + e + "\n";
  }
  out += "C=" + std::to_string(p.m_ClosureEnvironments.size()) +
         ",P=" + std::to_string(p.m_AsyncPolls.size()) + "\n";
  if (p.m_NonRootBodyChecks) {
    out +=
        "NB=" + std::to_string(p.m_NonRootBodyChecks->m_ConstForReqs.size()) +
        "," + std::to_string(p.m_NonRootBodyChecks->m_GenericEdges.size()) +
        "," +
        std::to_string(p.m_NonRootBodyChecks->m_StaticAssertReqs.size()) +
        "\n";
  }
  return out;
}

void RunParityCheck(size_t jobs, std::string& out_serialized) {
  BuiltFixture fix = MakeProgram();
  // Pre-existing diagnostic at sequence 10 to check monotonic continuation
  // across merge.
  fix.program.m_Units[0]->m_Source->m_Diagnostics.push_back(
      Diagnostic{"E0001", "preexisting", Span{0, 1}, std::nullopt, {}, 10});

  // A diagnostic can stop the serial prefix before any unit is ready for
  // workers.
  const auto empty_plan = PlanBodyTasks(fix.program, {}, 1000, 64, true);
  Require(empty_plan.has_value() && empty_plan->empty(),
          "an empty active batch must not schedule uninitialized units");

  // Reverse unit order deliberately passed in to verify PlanBodyTasks
  // normalizes it.
  auto keys_res = PlanBodyTasks(fix.program, {3, 2, 1, 0}, 1000, 64, true);
  Require(keys_res.has_value(), "PlanBodyTasks failed");
  std::vector<BodyTaskKey> keys = std::move(*keys_res);

  Require(!keys.empty(), "expected planned body tasks");
  for (size_t i = 0; i < keys.size(); ++i) {
    Require(keys[i].m_UnitIndex != 1, "snapshot_hydrated unit must be excluded");
    if (i > 0) {
      Require(keys[i - 1] < keys[i],
              "plan_body_tasks keys must be strictly ordered");
      Require(static_cast<int64_t>(keys[i - 1].m_BaseSymbol) +
                      keys[i - 1].m_SymbolStride <=
                  keys[i].m_BaseSymbol,
              "symbol intervals overlap");
    }
  }

  std::vector<std::pair<size_t, std::string>> committed_instances;
  std::vector<std::string> merged_effects;
  std::vector<BodyResult> raw_results;

  BodyMergeStats stats = RunParallelBodyChecks(
      fix.program, keys, ReadBodyWorkerPolicy(jobs),
      [&](BodyResult& br) {
        // Reversed sleep jitter so later tasks often finish earlier under
        // parallel pool.
        const size_t delay_ms =
            (keys.size() - (br.m_Key.m_UnitIndex * 3 + br.m_Key.m_DeclIndex)) % 5;
        if (jobs > 1 && delay_ms > 0) {
          std::this_thread::sleep_for(std::chrono::milliseconds(delay_ms));
        }
        const int32_t s0 = br.AllocSymbol();
        const int32_t s1 = br.AllocSymbol();
        Require(s0 == br.m_Key.m_BaseSymbol && s1 == br.m_Key.m_BaseSymbol + 1,
                "unexpected local symbol assignment");
        Require(!br.m_SymbolBudgetExhausted,
                "symbol budget should not exhaust on 2 allocs");

        br.m_Telemetry.m_BodiesChecked = 1;
        br.m_Telemetry.m_BorrowRuns = 1;
        br.m_Telemetry.m_BorrowWork = 10 + br.m_Key.m_UnitIndex + br.m_Key.m_DeclIndex;

        br.RecordDiagnostic(Diagnostic{
            "E0301",
            "diag_" + std::to_string(br.m_Key.m_UnitIndex) + "_" +
                std::to_string(br.m_Key.m_DeclIndex) + "_" +
                (br.m_Key.m_IsSynthesized ? "s" : "f"),
            Span{0, 1},
            {},
        });
        if (br.m_Key.m_DeclIndex % 2 == 0) {
          br.RecordWarning(Diagnostic{"W0001", "warn", Span{0, 1}, {}});
        }

        // Intentional canonical instance collision across workers (dedup winner
        // = earliest task).
        DeferredInstanceRequest req;
        req.m_Kind = DeferredInstanceRequest::Kind::ResultShape;
        req.m_CanonicalKey =
            "Res<shared_" +
            std::to_string((br.m_Key.m_UnitIndex + br.m_Key.m_DeclIndex) % 3) + ">";
        br.RecordInstance(std::move(req));

        auto env = std::make_unique<Structure>();
        env->m_Name = "Closure_" + std::to_string(br.m_Key.m_UnitIndex) + "_" +
                    std::to_string(br.m_Key.m_DeclIndex);
        br.m_ClosureEnvironments.push_back(std::move(env));

        BodyLocalLoans loans;
        loans.m_ReplacesParameters = {(br.m_Key.m_DeclIndex % 2) == 0, false};
        loans.m_BorrowWork = br.m_Telemetry.m_BorrowWork;
        br.m_Loans = std::move(loans);

        br.RecordEffect(RecordedEffect{
            SummaryEffect::Tuple,
            "u" + std::to_string(br.m_Key.m_UnitIndex),
            "m" + std::to_string(br.m_Key.m_DeclIndex),
            {"a"},
        });

        if (!br.m_Key.m_IsSynthesized && br.m_Key.m_UnitIndex == 2 &&
            br.m_Key.m_DeclIndex == 2) {
          SetThreadBail(ThreadBailKind::Stop);
          return;
        }
      },
      &raw_results,
      [&](const BodyResult& br, const DeferredInstanceRequest& req) {
        committed_instances.emplace_back(br.m_Key.m_UnitIndex, req.m_CanonicalKey);
      },
      [&](const BodyResult& br) {
        for (const auto& fx : br.m_Effects) {
          merged_effects.push_back(fx.m_Primary + ":" + fx.m_Member);
        }
      });

  Require(raw_results.size() == keys.size(), "missing results");
  Require(stats.m_StoppedCount == 1, "expected exactly 1 stopped task");
  Require(stats.m_UniqueInstancesCommitted == 3,
          "expected 3 unique canonical instances");
  Require(stats.m_DuplicateInstancesDeduped == keys.size() - 3,
          "expected remaining deduped");
  out_serialized =
      SnapshotState(fix.program, stats, committed_instances, merged_effects);
}

}  // namespace

static int RunProbe() {
  // 1. Test symbol budget exhaustion + INT32_MAX & negative boundary safety
  // cleanly.
  {
    BodyResult r;
    r.ResetFor(BodyTaskKey{0, 0, false, 500, 2});
    Require(r.AllocSymbol() == 500, "first alloc mismatch");
    Require(r.AllocSymbol() == 501, "second alloc mismatch");
    Require(!r.m_SymbolBudgetExhausted, "premature overflow");
    Require(r.AllocSymbol() == -1, "overflow did not clamp");
    Require(r.m_SymbolBudgetExhausted, "overflow flag not set");

    BodyResult hi;
    hi.ResetFor(BodyTaskKey{0, 0, false, INT32_MAX - 1, 1000});
    Require(hi.AllocSymbol() == INT32_MAX - 1, "INT32_MAX-1 alloc failed");
    Require(!hi.m_SymbolBudgetExhausted, "premature overflow near INT32_MAX");
    Require(hi.AllocSymbol() == -1, "INT32_MAX cap did not stop safely");
    Require(hi.m_SymbolBudgetExhausted, "INT32_MAX overflow flag not set");

    BodyResult neg;
    neg.ResetFor(BodyTaskKey{0, 0, false, -5, 10});
    Require(neg.AllocSymbol() == -1 && neg.m_SymbolBudgetExhausted,
            "negative base must fail");
  }

  // 1b. Dynamic stride shrink under tight INT32_MAX headroom & negative base
  // rejection.
  {
    BuiltFixture tight_fix = MakeProgram();
    const auto shrunk_res =
        PlanBodyTasks(tight_fix.program, {0}, INT32_MAX - 10, 64, false);
    Require(shrunk_res.has_value(), "PlanBodyTasks tight range failed");
    const auto& shrunk = *shrunk_res;
    Require(shrunk.size() == 4, "tight range must not silently drop tasks");
    Require(shrunk[0].m_SymbolStride == 2,
            "expected dynamically shrunk stride=2");
    const auto bad_arg = PlanBodyTasks(tight_fix.program, {0}, -1, 64, false);
    Require(!bad_arg.has_value(),
            "negative initial_base_symbol must return an error");
  }

  // 2. Test deterministic parity across jobs=1 and jobs=8 under reverse sleep
  // jitter.
  std::string serial_out, parallel_out;
  RunParityCheck(1, serial_out);
  RunParityCheck(8, parallel_out);
  Require(serial_out == parallel_out,
          "jobs=1 vs jobs=8 output diverged:\nSERIAL:\n" + serial_out +
              "\nPARALLEL:\n" + parallel_out);

  // 3. Verify kill switch AGNI_PARALLEL_BODIES=off.
  Require(ProcessVariable("AGNI_PARALLEL_BODIES", "off").Apply(),
          "could not disable parallel bodies");
  const auto disabled = ReadBodyWorkerPolicy(8);
  Require(!disabled.m_Enabled, "kill switch did not disable parallel bodies");
  Require(disabled.Workers(16) == 1, "kill switch did not clamp workers to 1");
  Require(ProcessVariable("AGNI_PARALLEL_BODIES").Apply(),
          "could not restore parallel bodies");

  const auto resumed = ReadBodyWorkerPolicy(8);
  Require(
      disabled.Workers(16) == 1 && resumed.Workers(16) == 8 &&
          resumed.Workers(3) == 3 && resumed.Workers(0) == 1,
      "request worker selection changed after the environment was restored");
  // 4. Verify non-throwing ThreadBail kinds (kStop, kDeferred, kCancelled)
  // propagate cleanly through RunParallelBodyChecks without throwing.
  BuiltFixture err_fix = MakeProgram();
  auto err_keys_res = PlanBodyTasks(err_fix.program, {0}, 100, 16, false);
  Require(err_keys_res.has_value(), "PlanBodyTasks err_fix failed");
  std::vector<BodyTaskKey> err_keys = std::move(*err_keys_res);
  ClearThreadBail();
  std::vector<BodyResult> bail_results;
  const BodyMergeStats bail_stats = RunParallelBodyChecks(
      err_fix.program, err_keys, ReadBodyWorkerPolicy(4),
      [](BodyResult& br) {
        if (br.m_Key.m_DeclIndex == 0) {
          SetThreadBail(ThreadBailKind::Stop);
        } else if (br.m_Key.m_DeclIndex == 1) {
          SetThreadBail(ThreadBailKind::Deferred);
        } else if (br.m_Key.m_DeclIndex == 2) {
          SetThreadBail(ThreadBailKind::Cancelled);
        }
      },
      &bail_results);
  Require(CurrentThreadBail() == ThreadBailKind::None,
          "worker bail leaked onto caller thread");
  Require(bail_stats.m_StoppedCount == 2,
          "expected kStop and kCancelled tasks to record stopped");
  for (const auto& br : bail_results) {
    if (br.m_Key.m_DeclIndex == 0 || br.m_Key.m_DeclIndex == 2) {
      Require(br.m_Stopped, "expected kStop/kCancelled task to record stopped");
    } else if (br.m_Key.m_DeclIndex == 1) {
      Require(!br.m_Stopped, "expected kDeferred task to stay non-stopped");
    }
  }

  std::printf(
      "ok l4_10_body_result (tasks=%zu, jobs=1_eq_8, symbol_bounds, "
      "kill_switch, thread_bail)\n",
      err_keys.size());
  return 0;
}

}  // namespace Agni

int main() {
  try {
    return Agni::RunProbe();
  } catch (const std::exception& error) {
    std::fprintf(stderr, "%s\n", error.what());
    return 1;
  }
}
