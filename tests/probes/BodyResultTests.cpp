#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <optional>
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

namespace Agni
{
namespace
{

void Require(bool cond, const std::string& msg)
{
    if (!cond)
    {
        std::fprintf(stderr, "FAIL: %s\n", msg.c_str());
        std::exit(1);
    }
}

class ScopedEnvVar
{
public:
    explicit ScopedEnvVar(const char* name) : m_Name(name)
    {
        const auto k_Prev = TryEnvironmentValue(name);
        Require(k_Prev.has_value(), "could not inspect environment variable");
        m_Previous = *k_Prev;
    }

    ScopedEnvVar(const ScopedEnvVar&) = delete;
    auto operator=(const ScopedEnvVar&) -> ScopedEnvVar& = delete;

    ~ScopedEnvVar()
    {
        if (m_Previous)
        {
            (void)ProcessVariable(m_Name, *m_Previous).Apply();
        }
        else
        {
            (void)ProcessVariable(m_Name).Apply();
        }
    }

private:
    std::string m_Name;
    std::optional<std::string> m_Previous;
};

auto SameTask(const BodyTaskKey& a, const BodyTaskKey& b) noexcept -> bool
{
    return a.m_UnitIndex == b.m_UnitIndex && a.m_DeclIndex == b.m_DeclIndex && a.m_IsSynthesized == b.m_IsSynthesized;
}

struct BuiltFixture
{
    std::vector<std::unique_ptr<Source>> m_Sources;
    Program m_Program;
};

auto MakeProgram() -> BuiltFixture
{
    BuiltFixture fix;
    for (size_t ui = 0; ui < 4; ++ui)
    {
        auto src = std::make_unique<Source>(Source{
            "unit_" + std::to_string(ui) + ".agni",
            "module u" + std::to_string(ui) + ";\nfn dummy() {}\n",
            {},
        });
        if (!src->TryValidate())
        {
            std::abort();
        }
        auto unit = std::make_unique<Unit>();
        unit->m_Storage = std::move(src);
        unit->m_Source = unit->m_Storage.get();
        unit->m_Module.m_Name = "u" + std::to_string(ui);
        if (ui == 1)
        {
            unit->m_SnapshotHydrated = true; // must be skipped by PlanBodyTasks
        }
        for (size_t fi = 0; fi < 5; ++fi)
        {
            Function fn;
            fn.m_Name = "fn_" + std::to_string(ui) + "_" + std::to_string(fi);
            fn.m_LinkName = unit->m_Module.m_Name + "::" + fn.m_Name;
            if (ui == 0 && fi == 1)
            {
                fn.m_SummarySkipped = true;
            }
            if (ui == 2 && fi == 3)
            {
                fn.m_Poisoned = true;
            }
            unit->m_Module.m_Functions.push_back(std::move(fn));
        }
        auto sm = std::make_unique<Function>();
        sm->m_Name = "synth_" + std::to_string(ui);
        sm->m_LinkName = unit->m_Module.m_Name + "::" + sm->m_Name;
        unit->m_Module.m_SynthesizedMethods.push_back(std::move(sm));
        fix.m_Program.m_Units.push_back(std::move(unit));
    }
    return fix;
}

auto SnapshotState(const Program& p, const BodyMergeStats& stats,
                   const std::vector<std::pair<size_t, std::string>>& instances,
                   const std::vector<std::string>& effects) -> std::string
{
    std::string out;
    out += "stats=" + std::to_string(stats.m_TasksMerged) + "," + std::to_string(stats.m_StoppedCount) + "," +
           std::to_string(stats.m_DiagnosticsMerged) + "," + std::to_string(stats.m_WarningsMerged) + "," +
           std::to_string(stats.m_UniqueInstancesCommitted) + "," + std::to_string(stats.m_DuplicateInstancesDeduped) +
           "," + std::to_string(stats.m_ClosuresCommitted) + "," + std::to_string(stats.m_AsyncPollsCommitted) + "," +
           std::to_string(stats.m_EffectsMerged) + "," + std::to_string(stats.m_Telemetry.m_BodiesChecked) + "," +
           std::to_string(stats.m_Telemetry.m_BorrowRuns) + "," + std::to_string(stats.m_Telemetry.m_BorrowWork) + "\n";

    for (size_t ui = 0; ui < p.m_Units.size(); ++ui)
    {
        const auto& u = *p.m_Units[ui];
        for (const auto& d : u.m_Source->m_Diagnostics)
        {
            out += "D|" + std::to_string(ui) + "|" + std::to_string(d.m_Sequence) + "|" + d.m_Code + "|" + d.m_Message +
                   "\n";
        }
        for (const auto& w : u.m_Source->m_Warnings)
        {
            out += "W|" + std::to_string(ui) + "|" + std::to_string(w.m_Sequence) + "|" + w.m_Code + "|" + w.m_Message +
                   "\n";
        }
        for (size_t fi = 0; fi < u.m_Module.m_Functions.size(); ++fi)
        {
            const auto& f = u.m_Module.m_Functions[fi];
            if (!f.m_ReplacesParameters.empty())
            {
                out += "L|" + std::to_string(ui) + "|" + std::to_string(fi) + "|";
                for (const bool k_B : f.m_ReplacesParameters)
                {
                    out.push_back(k_B ? '1' : '0');
                }
                out += '\n';
            }
        }
    }
    for (const auto& [k_OwnerU, k_Key] : instances)
    {
        out += "I|" + std::to_string(k_OwnerU) + "|" + k_Key + "\n";
    }
    for (const auto& e : effects)
    {
        out += "E|" + e + "\n";
    }
    out += "C=" + std::to_string(p.m_ClosureEnvironments.size()) + ",P=" + std::to_string(p.m_AsyncPolls.size()) + "\n";
    if (p.m_NonRootBodyChecks)
    {
        out += "NB=" + std::to_string(p.m_NonRootBodyChecks->m_ConstForReqs.size()) + "," +
               std::to_string(p.m_NonRootBodyChecks->m_GenericEdges.size()) + "," +
               std::to_string(p.m_NonRootBodyChecks->m_StaticAssertReqs.size()) + "\n";
    }
    return out;
}

void RunParityCheck(size_t jobs, std::string& outSerialized)
{
    BuiltFixture fix = MakeProgram();
    // Pre-existing diagnostic at sequence 10 to check monotonic continuation
    // across merge.
    fix.m_Program.m_Units[0]->m_Source->m_Diagnostics.push_back(
        Diagnostic{"E0001", "preexisting", Span{0, 1}, std::nullopt, {}, 10});

    // A diagnostic can stop the serial prefix before any unit is ready for
    // workers.
    const auto k_EmptyPlan = PlanBodyTasks(fix.m_Program, {}, 1000, 64, true);
    Require(k_EmptyPlan.has_value() && k_EmptyPlan->empty(),
            "an empty active batch must not schedule uninitialized units");

    // Reverse unit order deliberately passed in to verify PlanBodyTasks
    // normalizes it.
    auto keysRes = PlanBodyTasks(fix.m_Program, {3, 2, 1, 0}, 1000, 64, true);
    Require(keysRes.has_value(), "PlanBodyTasks failed");
    std::vector<BodyTaskKey> keys = std::move(*keysRes);

    Require(!keys.empty(), "expected planned body tasks");
    for (size_t i = 0; i < keys.size(); ++i)
    {
        Require(keys[i].m_UnitIndex != 1, "snapshot_hydrated unit must be excluded");
        if (i > 0)
        {
            Require(keys[i - 1] < keys[i], "plan_body_tasks keys must be strictly ordered");
            Require(static_cast<int64_t>(keys[i - 1].m_BaseSymbol) + keys[i - 1].m_SymbolStride <= keys[i].m_BaseSymbol,
                    "symbol intervals overlap");
        }
    }

    std::vector<std::pair<size_t, std::string>> committedInstances;
    std::vector<std::string> mergedEffects;
    std::vector<BodyResult> rawResults;

    // Force an explicit enabled policy so ambient AGNI_PARALLEL_BODIES=off
    // cannot silently turn the parallel parity check into serial-vs-serial.
    const BodyWorkerPolicy k_Policy{true, jobs};
    const size_t k_SelectedWorkers = k_Policy.Workers(keys.size());
    Require(k_Policy.m_Enabled, "parity policy must be enabled");
    if (jobs == 1)
    {
        Require(k_SelectedWorkers == 1, "serial parity run must select 1 worker");
    }
    else
    {
        Require(k_SelectedWorkers > 1, "parallel parity run must select multiple workers");
    }

    const BodyMergeStats k_Stats = RunParallelBodyChecks(
        fix.m_Program, keys, k_Policy,
        [&](BodyResult& br)
        {
            // Reversed sleep jitter so later tasks often finish earlier under
            // parallel pool.
            const size_t k_DelayMs = (keys.size() - (br.m_Key.m_UnitIndex * 3 + br.m_Key.m_DeclIndex)) % 5;
            if (jobs > 1 && k_DelayMs > 0)
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(k_DelayMs));
            }
            const int32_t k_S0 = br.AllocSymbol();
            const int32_t k_S1 = br.AllocSymbol();
            Require(k_S0 == br.m_Key.m_BaseSymbol && k_S1 == br.m_Key.m_BaseSymbol + 1,
                    "unexpected local symbol assignment");
            Require(!br.m_SymbolBudgetExhausted, "symbol budget should not exhaust on 2 allocs");

            br.m_Telemetry.m_BodiesChecked = 1;
            br.m_Telemetry.m_BorrowRuns = 1;
            br.m_Telemetry.m_BorrowWork = 10 + br.m_Key.m_UnitIndex + br.m_Key.m_DeclIndex;

            br.RecordDiagnostic(Diagnostic{
                "E0301",
                "diag_" + std::to_string(br.m_Key.m_UnitIndex) + "_" + std::to_string(br.m_Key.m_DeclIndex) + "_" +
                    (br.m_Key.m_IsSynthesized ? "s" : "f"),
                Span{0, 1},
                {},
            });
            if (br.m_Key.m_DeclIndex % 2 == 0)
            {
                br.RecordWarning(Diagnostic{"W0001", "warn", Span{0, 1}, {}});
            }

            // Intentional canonical instance collision across workers (dedup winner
            // = earliest task).
            DeferredInstanceRequest req;
            req.m_Kind = DeferredInstanceRequest::Kind::ResultShape;
            req.m_CanonicalKey =
                "Res<shared_" + std::to_string((br.m_Key.m_UnitIndex + br.m_Key.m_DeclIndex) % 3) + ">";
            br.RecordInstance(std::move(req));

            auto env = std::make_unique<Structure>();
            env->m_Name =
                "Closure_" + std::to_string(br.m_Key.m_UnitIndex) + "_" + std::to_string(br.m_Key.m_DeclIndex);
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

            if (!br.m_Key.m_IsSynthesized && br.m_Key.m_UnitIndex == 2 && br.m_Key.m_DeclIndex == 2)
            {
                SetThreadBail(ThreadBailKind::Stop);
                return;
            }
        },
        &rawResults,
        [&](const BodyResult& br, const DeferredInstanceRequest& req)
        {
            committedInstances.emplace_back(br.m_Key.m_UnitIndex, req.m_CanonicalKey);
        },
        [&](const BodyResult& br)
        {
            for (const auto& fx : br.m_Effects)
            {
                mergedEffects.push_back(fx.m_Primary + ":" + fx.m_Member);
            }
        });

    Require(rawResults.size() == keys.size(), "missing results");
    Require(k_Stats.m_StoppedCount == 1, "expected exactly 1 stopped task");
    Require(k_Stats.m_UniqueInstancesCommitted == 3, "expected 3 unique canonical instances");
    Require(k_Stats.m_DuplicateInstancesDeduped == keys.size() - 3, "expected remaining deduped");
    outSerialized = SnapshotState(fix.m_Program, k_Stats, committedInstances, mergedEffects);
}

} // namespace

static auto RunProbe() -> int
{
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
        Require(neg.AllocSymbol() == -1 && neg.m_SymbolBudgetExhausted, "negative base must fail");
    }

    // 1b. Dynamic stride shrink under tight INT32_MAX headroom & negative base
    // rejection.
    {
        const BuiltFixture k_TightFix = MakeProgram();
        const auto k_ShrunkRes = PlanBodyTasks(k_TightFix.m_Program, {0}, INT32_MAX - 10, 64, false);
        Require(k_ShrunkRes.has_value(), "PlanBodyTasks tight range failed");
        const auto& shrunk = *k_ShrunkRes;
        Require(shrunk.size() == 4, "tight range must not silently drop tasks");
        Require(shrunk[0].m_SymbolStride == 2, "expected dynamically shrunk stride=2");
        const auto k_BadArg = PlanBodyTasks(k_TightFix.m_Program, {0}, -1, 64, false);
        Require(!k_BadArg.has_value(), "negative initial_base_symbol must return an error");
    }

    // 2. Test deterministic parity across jobs=1 and jobs=8 under reverse sleep
    // jitter.
    std::string serialOut;
    std::string parallelOut;
    RunParityCheck(1, serialOut);
    RunParityCheck(8, parallelOut);
    Require(serialOut == parallelOut,
            "jobs=1 vs jobs=8 output diverged:\nSERIAL:\n" + serialOut + "\nPARALLEL:\n" + parallelOut);

    // 3. Verify kill switch AGNI_PARALLEL_BODIES=off with RAII restore so
    // inherited environment values are preserved after the probe check.
    {
        const ScopedEnvVar k_EnvGuard("AGNI_PARALLEL_BODIES");
        Require(ProcessVariable("AGNI_PARALLEL_BODIES", "off").Apply(), "could not disable parallel bodies");
        const auto k_Disabled = ReadBodyWorkerPolicy(8);
        Require(!k_Disabled.m_Enabled, "kill switch did not disable parallel bodies");
        Require(k_Disabled.Workers(16) == 1, "kill switch did not clamp workers to 1");

        Require(ProcessVariable("AGNI_PARALLEL_BODIES").Apply(), "could not unset parallel bodies");
        const auto k_Resumed = ReadBodyWorkerPolicy(8);
        Require(k_Resumed.m_Enabled, "unsetting kill switch did not re-enable parallel bodies");
        Require(k_Disabled.Workers(16) == 1 && k_Resumed.Workers(16) == 8 && k_Resumed.Workers(3) == 3 &&
                    k_Resumed.Workers(0) == 1,
                "request worker selection changed after the environment was restored");
    }
    // 4. Verify non-throwing ThreadBail kinds (kStop, kDeferred, kCancelled)
    // propagate cleanly through RunParallelBodyChecks without throwing.
    BuiltFixture errFix = MakeProgram();
    auto errKeysRes = PlanBodyTasks(errFix.m_Program, {0}, 100, 16, false);
    Require(errKeysRes.has_value(), "PlanBodyTasks err_fix failed");
    const std::vector<BodyTaskKey> k_ErrKeys = std::move(*errKeysRes);
    Require(k_ErrKeys.size() >= 3, "expected at least 3 live planned body tasks for bail test");
    const BodyTaskKey k_StopKey = k_ErrKeys[0];
    const BodyTaskKey k_DeferredKey = k_ErrKeys[1];
    const BodyTaskKey k_CancelKey = k_ErrKeys[2];
    const BodyWorkerPolicy k_BailPolicy{true, 4};
    Require(k_BailPolicy.Workers(k_ErrKeys.size()) > 1, "bail test policy must select multiple workers");
    ClearThreadBail();
    std::atomic<size_t> stopHits{0};
    std::atomic<size_t> deferredHits{0};
    std::atomic<size_t> cancelHits{0};
    std::vector<BodyResult> bailResults;
    const BodyMergeStats k_BailStats = RunParallelBodyChecks(
        errFix.m_Program, k_ErrKeys, k_BailPolicy,
        [&](BodyResult& br)
        {
            if (SameTask(br.m_Key, k_StopKey))
            {
                stopHits.fetch_add(1, std::memory_order_relaxed);
                SetThreadBail(ThreadBailKind::Stop);
            }
            else if (SameTask(br.m_Key, k_DeferredKey))
            {
                deferredHits.fetch_add(1, std::memory_order_relaxed);
                SetThreadBail(ThreadBailKind::Deferred);
            }
            else if (SameTask(br.m_Key, k_CancelKey))
            {
                cancelHits.fetch_add(1, std::memory_order_relaxed);
                SetThreadBail(ThreadBailKind::Cancelled);
            }
        },
        &bailResults);
    Require(CurrentThreadBail() == ThreadBailKind::None, "worker bail leaked onto caller thread");
    Require(stopHits.load() == 1, "expected exactly 1 Stop bail observation");
    Require(deferredHits.load() == 1, "expected exactly 1 Deferred bail observation");
    Require(cancelHits.load() == 1, "expected exactly 1 Cancelled bail observation");
    Require(k_BailStats.m_StoppedCount == 2, "expected kStop and kCancelled tasks to record stopped");
    for (const auto& br : bailResults)
    {
        if (SameTask(br.m_Key, k_StopKey) || SameTask(br.m_Key, k_CancelKey))
        {
            Require(br.m_Stopped, "expected kStop/kCancelled task to record stopped");
        }
        else if (SameTask(br.m_Key, k_DeferredKey))
        {
            Require(!br.m_Stopped, "expected kDeferred task to stay non-stopped");
        }
        else
        {
            Require(!br.m_Stopped, "unexpected stopped flag on unaffected task");
        }
    }

    std::printf("ok l4_10_body_result (tasks=%zu, jobs=1_eq_8, symbol_bounds, "
                "kill_switch, thread_bail)\n",
                k_ErrKeys.size());
    return 0;
}

} // namespace Agni

auto main() -> int
{
    return Agni::RunProbe();
}
