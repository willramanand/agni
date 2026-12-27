#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <ios>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <vector>

#include "analysis/PassReport.hpp"
#include "analysis/BorrowPolicy.hpp"
#include "base/concurrency/WorkerLimits.hpp"
#include "base/concurrency/WorkerPool.hpp"
#include "base/Hash.hpp"
#include "base/OriginWork.hpp"
#include "borrow/Check.hpp"
#include "borrow/Facts.hpp"
#include "borrow/options/BorrowOptions.hpp"
#include "borrow/PlaceIndex.hpp"
#include "borrow/ReceiverViews.hpp"
#include "borrow/Replay.hpp"
#include "borrow/Results.hpp"
#include "borrow/Work.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "diagnostics/ItemPaths.hpp"
#include "diagnostics/Recovery.hpp"
#include "model/BodySummaries.hpp"
#include "model/Function.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"
#include "support/json_escape/JsonEscape.hpp"
#include "source/SourceFile.hpp"
#include "source/SourceLimits.hpp"
#include "source/Span.hpp"
#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif

namespace Agni::BorrowInternal
{
namespace
{
auto BorrowRunsCounter() -> std::atomic<uint64_t>&
{
    static std::atomic<uint64_t> borrowRuns{0};
    return borrowRuns;
}

auto RunCounter(const Program& program, size_t unit, OriginCounters counters) -> uint64_t*
{
    if (unit >= program.m_Units.size())
    {
        return nullptr;
    }
    auto* work = counters.ForUnit(program.m_Units[unit]->m_ShippedStd);
    return work ? &work->m_BorrowRuns : nullptr;
}
} // namespace

// Test hook (history.md#borrow-sparse sp1): AGNI_INTERNAL_BORROW_LOG=<dir>
// appends one JSON line per checked body to <dir>/<pid>.jsonl, so
// tests/borrow_diff.py can compare two compilers body by body: BLAKE3 of the
// source text, function name + start byte, verdict, number of errors, the first
// error (code, primary span, message, related notes), the body's work units and
// the engine (sp6b: "dense" | "sparse", never compared). Output only: the pass
// reads nothing back, so no verdict can change.
class BorrowLog
{
public:
    // A run owns its source hash cache. Another request may reuse the same
    // addresses for different source texts.
    // `first` = index of the body's first diagnostic in source.diagnostics
    // (before the body ran). A replayed body (D182) adds
    // "replay":{"code","span","units","us"}: the sparse engine's own first error,
    // the dense replay's units (inside "units"), its wall time and "out":true
    // when the replay ran out of the shared budget (the sparse diagnostics
    // stand).
    void Record(const Source& source, const Function& function, size_t first, uint64_t units, const Replay& replay)
    {
        const std::lock_guard k_Guard(m_Lock);
        auto [found, fresh] = m_Hashes.try_emplace(&source);
        if (fresh)
        {
            found->second = HashHex(source.m_Text);
        }
        const size_t k_Errors = source.m_Diagnostics.size() > first ? source.m_Diagnostics.size() - first : 0;
        std::string line = "{\"hash\":" + Agni::Support::JsonString(found->second) +
                           ",\"function\":" + Agni::Support::JsonString(function.m_Name) +
                           ",\"start\":" + std::to_string(function.m_Span.m_Start) +
                           ",\"verdict\":" + (k_Errors ? "\"reject\"" : "\"accept\"") +
                           ",\"errors\":" + std::to_string(k_Errors);
        if (k_Errors)
        {
            const auto& d = source.m_Diagnostics[first];
            line += ",\"code\":" + Agni::Support::JsonString(d.m_Code) + ",\"span\":[" +
                    std::to_string(d.m_Span.m_Start) + "," + std::to_string(d.m_Span.m_End) +
                    "],\"message\":" + Agni::Support::JsonString(d.m_Message) + ",\"related\":[";
            for (size_t i = 0; i < d.m_Related.size(); ++i)
            {
                const auto& [k_At, k_Message] = d.m_Related[i];
                line += (i ? "," : "") + std::string("{\"span\":[") + std::to_string(k_At.m_Bytes.m_Start) + "," +
                        std::to_string(k_At.m_Bytes.m_End) + "],\"message\":" + Agni::Support::JsonString(k_Message) +
                        "}";
            }
            line += ']';
        }
        if (replay.m_SparseFirst)
        {
            const auto& d = *replay.m_SparseFirst;
            line += ",\"replay\":{\"code\":" + Agni::Support::JsonString(d.m_Code) + ",\"span\":[" +
                    std::to_string(d.m_Span.m_Start) + "," + std::to_string(d.m_Span.m_End) +
                    "],\"units\":" + std::to_string(units - replay.m_SparseUnits) +
                    ",\"us\":" + std::to_string(replay.m_Micros) + (replay.m_OutOfBudget ? ",\"out\":true}" : "}");
        }
        if (replay.m_AddressedMiss)
        {
            line += ",\"miss\":true,\"partial\":" + std::to_string(replay.m_MissPartial);
        }
        line += ",\"units\":" + std::to_string(units) + ",\"engine\":" +
                (m_Engine == Agni::Borrow::Engine::Sparse && !replay.m_Small ? "\"sparse\"" : "\"dense\"") +
                (replay.m_Small ? ",\"small\":true" : "") + "}\n";
        m_Out << line;
        m_Out.flush();
    }

    explicit BorrowLog(const std::string& directory, Agni::Borrow::Engine chosen) : m_Engine(chosen)
    {
        const std::filesystem::path k_Folder(directory);
        std::error_code ignored;
        std::filesystem::create_directories(k_Folder, ignored);
#ifdef _WIN32
        const auto k_Pid = static_cast<unsigned long long>(_getpid());
#else
        const auto k_Pid = static_cast<unsigned long long>(getpid());
#endif
        const auto k_Mode = static_cast<std::ios::openmode>(static_cast<unsigned>(std::ios::app) |
                                                            static_cast<unsigned>(std::ios::binary));
        m_Out.open(k_Folder / (std::to_string(k_Pid) + ".jsonl"), k_Mode);
    }

private:
    Agni::Borrow::Engine m_Engine;
    std::mutex m_Lock;
    std::ofstream m_Out;
    std::unordered_map<const Source*, std::string> m_Hashes;
};

// One recovery per function (D201). D100: a refused (or rejected) body's units
// count too. `root_only` (D241): only units[0]'s functions are checked; the
// other units' replacement bits are final already, and nothing they call is in
// units[0] (nothing imports the root), so only the root's bits can still
// change.
auto CheckBorrowFunctions(Program& program, uint64_t& work, bool rootOnly, const PassReport* report,
                          const std::vector<size_t>* onlyUnits = nullptr) -> bool
{
    BorrowAbort() = BorrowAbort::None;
    const auto* progress = report ? report->m_Progress : nullptr;
    const auto k_Counters = report ? report->m_Work : OriginCounters{};
    const Agni::Borrow::BorrowOptions k_Policy = ReadBorrowOptions();
    std::unique_ptr<BorrowLog> log;
    if (k_Policy.m_LogDirectory && !k_Policy.m_LogDirectory->empty())
    {
        log = std::make_unique<BorrowLog>(*k_Policy.m_LogDirectory, k_Policy.m_Engine);
    }
    std::vector<uint8_t> visitMask;
    if (onlyUnits)
    {
        visitMask.assign(program.m_Units.size(), 0);
        for (const size_t k_U : *onlyUnits)
        {
            if (k_U < visitMask.size())
            {
                visitMask[k_U] = 1;
            }
        }
    }
    const auto k_Visits = [&](size_t index)
    {
        if (onlyUnits)
        {
            return index < visitMask.size() && visitMask[index] != 0;
        }
        if (rootOnly)
        {
            return index == 0;
        }
        return index < program.m_Units.size() && !program.m_Units[index]->m_SnapshotHydrated;
    };
    std::vector<size_t> order;
    if (onlyUnits)
    {
        order.reserve(onlyUnits->size());
        for (const size_t k_U : program.m_Order)
        {
            if (k_Visits(k_U))
            {
                order.push_back(k_U);
            }
        }
    }
    else if (rootOnly)
    {
        order = {0};
    }
    else
    {
        order.reserve(program.m_Order.size());
        for (const size_t k_U : program.m_Order)
        {
            if (k_Visits(k_U))
            {
                order.push_back(k_U);
            }
        }
    }
    // P2 b4: a summarized unit's plain bodies keep their recorded bits and are
    // not walked; a plain body that reports here is never summarized.
    auto* const k_Summaries = (rootOnly || onlyUnits) ? nullptr : program.m_BodySummaries;
    if (k_Summaries)
    {
        ApplySummaryBits(program);
    }
    const ReceiverViewLookup k_RvLookup(program);
    const size_t k_RvWorkers = FrontendWorkers(order.size());
    InferReceiverViews(program, k_RvLookup, order, k_RvWorkers);
    if (BorrowAborted())
    {
        return false;
    }
    if (!rootOnly && !onlyUnits)
    {
        // Count package-internal cross-unit receiver-view edges deterministically.
        uint64_t pkgEdges = 0;
        for (const size_t k_U : order)
        {
            const auto& unit = *program.m_Units[k_U];
            for (const auto& f : unit.m_Module.m_Functions)
            {
                if (f.m_InferredReceiverView.m_Active)
                {
                    ++pkgEdges;
                }
            }
        }
        program.m_SummaryViewEdges = pkgEdges;
    }
    // One unit's bodies in order; `spent` sums their meter readings (saturating).
    std::vector<BorrowResults::Edges> resultCalls(program.m_Units.size());
    std::vector<std::vector<std::string>> unitTaintedFns(program.m_Units.size());
    const auto k_CheckUnit = [&](size_t index, uint64_t& spent, uint64_t* runs)
    {
        resultCalls[index].clear();
        unitTaintedFns[index].clear();
        if (k_Summaries && k_Summaries->m_Trace)
        {
            k_Summaries->m_Observations[index].m_BorrowReports.clear();
        }
        const auto k_AddWork = [&]
        {
            spent = BorrowWork() > UINT64_MAX - spent ? UINT64_MAX : spent + BorrowWork();
        };
        auto& unit = *program.m_Units[index];
        const PassStep k_Step(progress, unit.m_Module.m_Name);
        const bool k_Skipped = k_Summaries && k_Summaries->Skips(index);
        const auto k_CheckFn = [&](Function& function)
        {
            if (function.m_CAbi == Function::CAbi::Extern || function.m_Builtin ||
                (unit.m_ShippedStd && function.m_LazyBody.m_End != 0))
            {
                // R6a.1 / L5.3: no body; declaration-only std bodies leave lazy_body
                // unparsed.
                function.m_ReplacesParameters.assign(function.m_Parameters.size(), false);
                function.m_ReplacementSpans.assign(function.m_Parameters.size(), Span{});
                return;
            }
            const bool k_Plain = k_Summaries && SummaryPlainFunction(function);
            const bool k_StageC = !k_Plain && k_Summaries && k_Summaries->m_CapturePerFn &&
                                  SummaryExclusion(function) == "single_return" && !function.m_PublicSymbol &&
                                  !function.m_PackageOnly;
            if (function.m_FnSummarySkipped || (k_Plain && k_Skipped && function.m_SummarySkipped))
            {
                return; // a4b: a skipped unit's copied bodies are still walked
            }
            const size_t k_First = unit.m_Source->m_Diagnostics.size();
            const size_t k_Warned = unit.m_Source->m_Warnings.size();
            // A plain body that reports anything makes its unit unsummarizable (P2
            // b4). Under m_CapturePerFn, Stage C private single-return bodies also
            // record fn-level taint without tainting the unit summary.
            const auto k_Taint = [&]
            {
                if (unit.m_Source->m_Diagnostics.size() == k_First && unit.m_Source->m_Warnings.size() == k_Warned)
                {
                    return;
                }
                if (k_Plain)
                {
                    k_Summaries->m_Tainted[index] = 1;
                    if (!function.m_LinkName.empty())
                    {
                        unitTaintedFns[index].push_back(function.m_LinkName);
                    }
                    if (k_Summaries->m_Trace)
                    {
                        k_Summaries->m_Observations[index].m_BorrowReports.push_back(&function);
                    }
                }
                else if (k_StageC && !function.m_LinkName.empty())
                {
                    unitTaintedFns[index].push_back(function.m_LinkName);
                }
            };
            Replay replay;
            RecoverBorrow(*unit.m_Source,
                          [&]
                          {
                              TryCheckBody(*unit.m_Source, function, program, k_Policy, runs, replay, &k_RvLookup,
                                           index, false, &resultCalls[index]);
                          });
            k_Taint();
            k_AddWork();
            if (log)
            {
                log->Record(*unit.m_Source, function, k_First, BorrowWork(), replay);
            }
        };
        for (auto& function : unit.m_Module.m_Functions)
        {
            k_CheckFn(function);
            if (BorrowAborted() || HasThreadBail())
            {
                return;
            }
        }
        for (const auto& function : unit.m_Module.m_SynthesizedMethods)
        {
            k_CheckFn(*function);
            if (BorrowAborted() || HasThreadBail())
            {
                return;
            }
        }
    };
    // P2 b3 (D-P2.42): units on the frontend pool. A body writes only its own
    // Function's replacement fields and its unit's diagnostics; the engine state
    // is thread_local. Kept serial for the hooks whose output order is per run
    // (borrow log, facts sink, liveness report), a forced engine (thread_local)
    // and bound thread scopes (editor cancellation, spellings). Any escape (error
    // limit Stop, internal error) rolls the units back and the serial loop reruns
    // them, so the outcome is always the serial one.
    const PassScope k_Stage(progress, AnalysisPass::Borrow, order.size());
    const size_t k_Workers = FrontendWorkers(order.size());
    const bool k_Parallel = k_Workers > 1 && !log && !BorrowFactsSink() && !k_Policy.m_Forced &&
                            !k_Policy.m_LivenessReport && !ThreadScopesBound();
    bool done = false;
    if (k_Parallel)
    {
        struct Mark
        {
            size_t m_Diagnostics, m_Warnings;
            uint8_t m_Tainted;
            uint64_t m_Runs = 0;
        };
        std::vector<Mark> marks;
        marks.reserve(order.size());
        for (const size_t k_Index : order)
        {
            const auto& source = *program.m_Units[k_Index]->m_Source;
            marks.push_back({source.m_Diagnostics.size(), source.m_Warnings.size(),
                             k_Summaries ? k_Summaries->m_Tainted[k_Index] : uint8_t{0}});
        }
        std::vector<uint64_t> spent(order.size(), 0);
        // LPT scheduling: dispatch heaviest units first so large stdlib modules do
        // not straggle at the end of topological post-order; diagnostics and work
        // still adopt in exact `order`.
        std::vector<size_t> workOrder(order.size());
        for (size_t i = 0; i < order.size(); ++i)
        {
            workOrder[i] = i;
        }
        std::sort(workOrder.begin(), workOrder.end(),
                  [&](size_t a, size_t b)
                  {
                      const auto& ua = *program.m_Units[order[a]];
                      const auto& ub = *program.m_Units[order[b]];
                      const size_t k_Sa = ua.m_Source ? ua.m_Source->m_Text.size() : 0;
                      const size_t k_Sb = ub.m_Source ? ub.m_Source->m_Text.size() : 0;
                      if (k_Sa != k_Sb)
                      {
                          return k_Sa > k_Sb;
                      }
                      return a < b;
                  });
        const bool k_Trace = k_Counters.m_User || k_Counters.m_Standard;
        std::atomic<bool> anyAborted{false};
        std::atomic<size_t> completed{0};
        RunPoolEx(k_Workers, order.size(),
                  PoolRunOptions{"borrow", ResourceClass::BorrowCheck, true, false, 1, 4, true, nullptr},
                  [&](size_t k)
                        {
                            const size_t k_I = workOrder[k];
                            // Publish worker counts only on success. A serial retry counts its own
                            // runs, even if a worker ran on the coordinator's thread.
                            uint64_t runs = 0;
                            struct BailGuard
                            {
                                BailGuard()
                                {
                                    BorrowAbort() = BorrowAbort::None;
                                    ClearThreadBail();
                                }
                                ~BailGuard()
                                {
                                    BorrowAbort() = BorrowAbort::None;
                                    ClearThreadBail();
                                }
                            } const k_BailGuard;
                            k_CheckUnit(order[k_I], spent[k_I], k_Trace ? &runs : nullptr);
                            if (BorrowAborted() || HasThreadBail())
                            {
                                anyAborted.store(true, std::memory_order_relaxed);
                                return false;
                            }
                            if (k_Trace)
                            {
                                marks[k_I].m_Runs = runs;
                            }
                            completed.fetch_add(1, std::memory_order_relaxed);
                            return true;
                        });
        done = !anyAborted.load(std::memory_order_relaxed) && completed.load(std::memory_order_relaxed) == order.size();
        for (size_t i = 0; i < order.size(); ++i)
        {
            auto& source = *program.m_Units[order[i]]->m_Source;
            if (done)
            {
                AdoptFailures(source,
                              marks[i].m_Diagnostics); // renumbered in unit order
                if (auto* runs = RunCounter(program, order[i], k_Counters))
                {
                    *runs += marks[i].m_Runs;
                }
                work = spent[i] > UINT64_MAX - work ? UINT64_MAX : work + spent[i];
                continue;
            }
            source.m_Diagnostics.erase(source.m_Diagnostics.begin() +
                                           static_cast<std::ptrdiff_t>(marks[i].m_Diagnostics),
                                       source.m_Diagnostics.end());
            source.m_Warnings.erase(source.m_Warnings.begin() + static_cast<std::ptrdiff_t>(marks[i].m_Warnings),
                                    source.m_Warnings.end());
            if (k_Summaries)
            {
                k_Summaries->m_Tainted[order[i]] = marks[i].m_Tainted;
            }
        }
    }
    if (!done)
    {
        if (progress)
        {
            progress->Reset(order.size()); // The serial retry counts every unit again.
        }
        for (const size_t k_Index : order)
        {
            uint64_t spent = 0;
            struct Add
            {
                uint64_t& m_Work;
                uint64_t& m_Spent;
                ~Add()
                {
                    m_Work = m_Spent > UINT64_MAX - m_Work ? UINT64_MAX : m_Work + m_Spent;
                }
            } const k_Add{work, spent};
            k_CheckUnit(k_Index, spent, RunCounter(program, k_Index, k_Counters));
            if (BorrowAborted() || HasThreadBail())
            {
                return false;
            }
        }
    }
    if (k_Summaries)
    {
        for (const size_t k_Index : order)
        {
            for (const auto& fnLink : unitTaintedFns[k_Index])
            {
                k_Summaries->RecordFnTaint(fnLink);
            }
        }
    }
    if (k_Summaries && k_Summaries->m_Trace)
    {
        BodyEffects effects;
        effects.Add(SummaryEffect::BorrowDiagnostic);
        for (auto& observation : k_Summaries->m_Observations)
        {
            for (const Function* function : observation.m_BorrowReports)
            {
                observation.Record(*function, effects);
            }
            observation.m_BorrowReports.clear();
        }
    }
    {
        // Result obligations can cross units, so meter the serial graph as
        // one pass at the normal per-pass ceiling, outside the body meters.
        const MeterPause k_Saved;
        BorrowWork() = 0;
        BorrowBudget() = WorkBudget(UINT64_MAX, BorrowWorkScale());
        BorrowAbort() = BorrowAbort::None;
        BorrowResults::Validate(program, resultCalls, Charge);
        if (BorrowAbort() == BorrowAbort::WorkBudget)
        {
            BorrowAbort() = BorrowAbort::None;
            FailBorrow(*program.m_Units.front()->m_Source, "E0002",
                       "generic result obligations exceed the borrow work budget", {});
        }
        work = std::min(work, UINT64_MAX - BorrowWork()) + BorrowWork();
    }
    if (BorrowAborted())
    {
        return false;
    }
    struct Caller
    {
        Function* m_Function;
        size_t m_Parameter;
        Span m_Span;
    };
    struct CallerKeyHash
    {
        auto operator()(const std::pair<std::string_view, size_t>& k) const noexcept -> size_t
        {
            return std::hash<std::string_view>{}(k.first) ^ (k.second * 0x9e3779b97f4a7c15ULL);
        }
    };
    std::unordered_map<std::pair<std::string_view, size_t>, std::vector<Caller>, CallerKeyHash> callers;
    std::vector<std::pair<Function*, size_t>> pending;
    for (size_t index = 0; index < program.m_Units.size(); ++index)
    {
        const auto& unit = program.m_Units[index];
        const auto k_NoteEdges = [&](Function& function)
        {
            for (size_t i = 0; i < function.m_ReplacesParameters.size(); ++i)
            {
                if (function.m_ReplacesParameters[i])
                {
                    pending.emplace_back(&function, i);
                }
            }
            if (!k_Visits(index))
            {
                return;
            }
            for (const auto& edge : function.m_ReplacementCalls)
            {
                callers[{std::string_view(edge.m_Callee), edge.m_CalleeParameter}].push_back(
                    {&function, edge.m_Parameter, edge.m_Span});
            }
        };
        for (auto& function : unit->m_Module.m_Functions)
        {
            k_NoteEdges(function);
        }
        for (const auto& function : unit->m_Module.m_SynthesizedMethods)
        {
            k_NoteEdges(*function);
        }
    }
    // Every parameter bit changes at most once, including through mutually
    // recursive calls.
    for (size_t i = 0; i < pending.size(); ++i)
    {
        auto [callee, parameter] = pending[i];
        const auto k_Found = callers.find({std::string_view(callee->m_LinkName), parameter});
        if (k_Found == callers.end())
        {
            continue;
        }
        for (const auto& caller : k_Found->second)
        {
            if (!caller.m_Function->m_ReplacesParameters[caller.m_Parameter])
            {
                caller.m_Function->m_ReplacesParameters[caller.m_Parameter] = true;
                caller.m_Function->m_ReplacementSpans[caller.m_Parameter] = caller.m_Span;
                pending.emplace_back(caller.m_Function, caller.m_Parameter);
            }
        }
    }
    for (size_t index = 0; index < program.m_Units.size(); ++index)
    {
        if (!k_Visits(index))
        {
            continue;
        }
        const auto& unit = program.m_Units[index];
        for (const auto& function : unit->m_Module.m_Functions)
        {
            RecoverBorrow(*unit->m_Source,
                          [&]
                          {
                              if (!function.m_DestructorTarget.empty() && !function.m_ReplacesParameters.empty() &&
                                  function.m_ReplacesParameters[0])
                              {
                                  FailBorrow(*unit->m_Source, "E0210",
                                             "a destructor cannot replace the object being destroyed, "
                                             "including through a helper call",
                                             function.m_ReplacementSpans[0]);
                              }
                          });
            if (BorrowAborted())
            {
                return false;
            }
        }
    }
    return true;
}
} // namespace Agni::BorrowInternal

namespace Agni
{
using BorrowInternal::BorrowAbort;
using BorrowInternal::BorrowRunsCounter;
using BorrowInternal::BorrowWork;
using BorrowInternal::CheckBorrowFunctions;
using BorrowInternal::FailBorrow;
using BorrowInternal::ReceiverViewLookup;
using BorrowInternal::RecoverBorrow;
using BorrowInternal::Replay;
using BorrowInternal::RunCounter;
using BorrowInternal::TryCheckBody;

auto TryCheckFrameCancellation(Program& program, Source& source, Function& function, OriginCounters counters) -> bool
{
    const ReceiverViewLookup k_Views(program);
    const auto k_Unit = std::ranges::find_if(program.m_Units,
                                             [&](const auto& u)
                                             {
                                                 return u->m_Source == &source;
                                             });
    Replay replay;
    const size_t k_Index = static_cast<size_t>(k_Unit - program.m_Units.begin());
    const bool k_Ok = TryCheckBody(source, function, program, ReadBorrowOptions(),
                                   RunCounter(program, k_Index, counters), replay, &k_Views, k_Index, true);
    BorrowAbort() = BorrowAbort::None;
    return k_Ok;
}

void CheckFrameCancellation(Program& program, Source& source, Function& function, OriginCounters counters)
{
    if (!TryCheckFrameCancellation(program, source, function, counters) &&
        CurrentThreadBail() != ThreadBailKind::Cancelled)
    {
        SetThreadBail(ThreadBailKind::Stop);
    }
}

static auto TryRecheckInstanceBorrows(Program& program, size_t unit, const Agni::Borrow::BorrowOptions& policy,
                                      Function& instance, const ReceiverViewLookup& views, uint64_t* work,
                                      OriginCounters counters) -> bool
{
    auto& source = *program.m_Units[unit]->m_Source;
    const size_t k_First = source.m_Diagnostics.size();
    Replay replay;
    std::optional<Diagnostic> broken;
    BorrowWork() = 0;
    RecoverBorrow(source,
                  [&]
                  {
                      TryCheckBody(source, instance, program, policy, RunCounter(program, unit, counters), replay,
                                   &views, unit);
                  });
    BorrowAbort() = BorrowAbort::None;
    if (work)
    {
        *work = BorrowWork() > UINT64_MAX - *work ? UINT64_MAX : *work + BorrowWork();
    }
    if (CurrentThreadBail() == ThreadBailKind::Cancelled)
    {
        source.m_Diagnostics.resize(k_First);
        return false;
    }
    if (source.m_Diagnostics.size() > k_First)
    {
        broken = source.m_Diagnostics[k_First];
        source.m_Diagnostics.resize(k_First);
    }
    if (broken)
    {
        FailBorrow(source, "E9000",
                   "internal compiler error: instance '" + instance.m_LinkName +
                       "' fails the borrow check its generic passed: " + broken->m_Code + " " + broken->m_Message +
                       "; please report",
                   broken->m_Span);
        BorrowAbort() = BorrowAbort::None;
        return false;
    }
    return true;
}

auto TryInstanceBorrowChecker(Program& program, uint64_t* work, OriginCounters counters)
    -> std::function<bool(size_t, Function&)>
{
    // Receiver views apply even when the program has no Task effects. Index
    // callees once, as in check_borrow_functions, then use each instance's
    // defining unit for visibility.
    const auto k_Views = std::make_shared<const ReceiverViewLookup>(program);
    return [&program, k_Views, work, counters, policy = ReadBorrowOptions()](size_t unit, Function& instance)
    {
        return TryRecheckInstanceBorrows(program, unit, policy, instance, *k_Views, work, counters);
    };
}

auto InstanceBorrowChecker(Program& program, uint64_t* work, OriginCounters counters)
    -> std::function<void(size_t, Function&)>
{
    auto check = TryInstanceBorrowChecker(program, work, counters);
    return [check = std::move(check)](size_t unit, Function& instance)
    {
        if (!check(unit, instance) && CurrentThreadBail() != ThreadBailKind::Cancelled)
        {
            SetThreadBail(ThreadBailKind::Stop);
        }
    };
}

auto TryCheckBorrows(Program& program, uint64_t& work, bool rootOnly, BorrowFacts* facts, const PassReport* report)
    -> bool
{
    // R3d.5 (D260): the facts sink for this check; one fact per site after the
    // fixpoints.
    struct Sink
    {
        BorrowFacts* m_Facts;
        BorrowFacts* m_Outer; // a check nested in another one (or a test) gets its sink back
        explicit Sink(BorrowFacts* to) : m_Facts(to), m_Outer(BorrowFactsSink())
        {
            BorrowFactsSink() = to;
        }
        Sink(const Sink&) = delete;
        auto operator=(const Sink&) -> Sink& = delete;
        ~Sink()
        {
            BorrowFactsSink() = m_Outer;
            if (m_Facts)
            {
                DedupeBorrowFacts(*m_Facts);
            }
        }
    } const k_Sink(facts);
    // The TypeFlags memos answer for this run only (types and traits are final
    // while it lasts).
    struct Run
    {
        Program& m_Program;
        uint64_t m_Outer;
        explicit Run(Program& p) : m_Program(p), m_Outer(p.m_BorrowRun)
        {
            m_Program.m_BorrowRun = ++BorrowRunsCounter();
        }
        Run(const Run&) = delete;
        auto operator=(const Run&) -> Run& = delete;
        ~Run()
        {
            m_Program.m_BorrowRun = m_Outer;
        }
    } const k_Run(program);
    // Diagnostics reach the entry source once, in report order (D202); any error
    // stops the build after every function was checked.
    auto& entry = *program.m_Units[0]->m_Source;
    const size_t k_EntryStart = entry.m_Diagnostics.size();
    std::vector<std::pair<const Source*, size_t>> starts;
    starts.reserve(program.m_Units.size());
    for (const auto& unit : program.m_Units)
    {
        starts.emplace_back(unit->m_Source, unit->m_Source->m_Diagnostics.size());
    }
    if (!rootOnly)
    {
        program.m_BorrowsChecked = false;
    }
    const bool k_Ok = CheckBorrowFunctions(program, work, rootOnly && program.m_BorrowsChecked, report);
    BorrowAbort() = BorrowAbort::None;
    if (k_Ok)
    {
        program.m_BorrowsChecked = true;
    }
    MergeDiagnostics(entry, k_EntryStart, starts);
    SpellItemPaths(program, entry, k_EntryStart);
    return k_Ok && entry.m_Diagnostics.size() <= k_EntryStart;
}

void CheckBorrows(Program& program, uint64_t& work, bool rootOnly, BorrowFacts* facts, const PassReport* report)
{
    if (!TryCheckBorrows(program, work, rootOnly, facts, report) && CurrentThreadBail() != ThreadBailKind::Cancelled)
    {
        SetThreadBail(ThreadBailKind::Stop);
    }
}

auto TryCheckBorrowsUnits(Program& program, const std::vector<size_t>& units, uint64_t& work, const PassReport* report)
    -> bool
{
    if (units.empty() || program.m_Units.empty())
    {
        return true;
    }
    struct Run
    {
        Program& m_Program;
        uint64_t m_Outer;
        explicit Run(Program& p) : m_Program(p), m_Outer(p.m_BorrowRun)
        {
            m_Program.m_BorrowRun = ++BorrowRunsCounter();
        }
        Run(const Run&) = delete;
        auto operator=(const Run&) -> Run& = delete;
        ~Run()
        {
            m_Program.m_BorrowRun = m_Outer;
        }
    } const k_Run(program);
    auto& entry = *program.m_Units[0]->m_Source;
    const size_t k_EntryStart = entry.m_Diagnostics.size();
    std::vector<std::pair<const Source*, size_t>> starts;
    starts.reserve(program.m_Units.size());
    for (const auto& unit : program.m_Units)
    {
        starts.emplace_back(unit->m_Source, unit->m_Source->m_Diagnostics.size());
    }
    const bool k_Ok = CheckBorrowFunctions(program, work, false, report, &units);
    BorrowAbort() = BorrowAbort::None;
    MergeDiagnostics(entry, k_EntryStart, starts);
    SpellItemPaths(program, entry, k_EntryStart);
    return k_Ok && entry.m_Diagnostics.size() <= k_EntryStart;
}

void CheckBorrowsUnits(Program& program, const std::vector<size_t>& units, uint64_t& work, const PassReport* report)
{
    if (!TryCheckBorrowsUnits(program, units, work, report) && CurrentThreadBail() != ThreadBailKind::Cancelled)
    {
        SetThreadBail(ThreadBailKind::Stop);
    }
}
} // namespace Agni
