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

namespace Agni::borrow_internal {
namespace {
std::atomic<uint64_t> borrow_runs{0};

uint64_t* RunCounter(const Program& program, size_t unit,
                     OriginCounters counters) {
  if (unit >= program.units.size()) return nullptr;
  auto* work = counters.ForUnit(program.units[unit]->shipped_std);
  return work ? &work->m_BorrowRuns : nullptr;
}
}  // namespace

// Test hook (history.md#borrow-sparse sp1): AGNI_INTERNAL_BORROW_LOG=<dir>
// appends one JSON line per checked body to <dir>/<pid>.jsonl, so
// tests/borrow_diff.py can compare two compilers body by body: BLAKE3 of the
// source text, function name + start byte, verdict, number of errors, the first
// error (code, primary span, message, related notes), the body's work units and
// the engine (sp6b: "dense" | "sparse", never compared). Output only: the pass
// reads nothing back, so no verdict can change.
class BorrowLog {
 public:
  // A run owns its source hash cache. Another request may reuse the same
  // addresses for different source texts.
  // `first` = index of the body's first diagnostic in source.diagnostics
  // (before the body ran). A replayed body (D182) adds
  // "replay":{"code","span","units","us"}: the sparse engine's own first error,
  // the dense replay's units (inside "units"), its wall time and "out":true
  // when the replay ran out of the shared budget (the sparse diagnostics
  // stand).
  void record(const Source& source, const Function& function, size_t first,
              uint64_t units, const Replay& replay) {
    std::lock_guard guard(lock);
    auto [found, fresh] = hashes.try_emplace(&source);
    if (fresh) {
      found->second = HashHex(source.m_Text);
    }
    const size_t errors = source.m_Diagnostics.size() > first
                              ? source.m_Diagnostics.size() - first
                              : 0;
    std::string line =
        "{\"hash\":" + Agni::Support::JsonString(found->second) +
        ",\"function\":" + Agni::Support::JsonString(function.name) +
        ",\"start\":" + std::to_string(function.span.m_Start) +
        ",\"verdict\":" + (errors ? "\"reject\"" : "\"accept\"") +
        ",\"errors\":" + std::to_string(errors);
    if (errors) {
      const auto& d = source.m_Diagnostics[first];
      line += ",\"code\":" + Agni::Support::JsonString(d.m_Code) + ",\"span\":[" +
              std::to_string(d.m_Span.m_Start) + "," + std::to_string(d.m_Span.m_End) +
              "],\"message\":" + Agni::Support::JsonString(d.m_Message) + ",\"related\":[";
      for (size_t i = 0; i < d.m_Related.size(); ++i) {
        const auto& [at, message] = d.m_Related[i];
        line += (i ? "," : "") + std::string("{\"span\":[") +
                std::to_string(at.m_Bytes.m_Start) + "," +
                std::to_string(at.m_Bytes.m_End) +
                "],\"message\":" + Agni::Support::JsonString(message) + "}";
      }
      line += ']';
    }
    if (replay.sparse_first) {
      const auto& d = *replay.sparse_first;
      line += ",\"replay\":{\"code\":" + Agni::Support::JsonString(d.m_Code) + ",\"span\":[" +
              std::to_string(d.m_Span.m_Start) + "," + std::to_string(d.m_Span.m_End) +
              "],\"units\":" + std::to_string(units - replay.sparse_units) +
              ",\"us\":" + std::to_string(replay.micros) +
              (replay.out_of_budget ? ",\"out\":true}" : "}");
    }
    if (replay.addressed_miss) {
      line +=
          ",\"miss\":true,\"partial\":" + std::to_string(replay.miss_partial);
    }
    line += ",\"units\":" + std::to_string(units) + ",\"engine\":" +
            (engine_ == Agni::Borrow::Engine::Sparse && !replay.small
                 ? "\"sparse\""
                 : "\"dense\"") +
            (replay.small ? ",\"small\":true" : "") + "}\n";
    out << line;
    out.flush();
  }

  explicit BorrowLog(const std::string& directory,
                     Agni::Borrow::Engine chosen)
      : engine_(chosen) {
    const std::filesystem::path folder(directory);
    std::error_code ignored;
    std::filesystem::create_directories(folder, ignored);
#ifdef _WIN32
    const auto pid = static_cast<unsigned long long>(_getpid());
#else
    const auto pid = static_cast<unsigned long long>(getpid());
#endif
    out.open(folder / (std::to_string(pid) + ".jsonl"),
             std::ios::app | std::ios::binary);
  }

 private:
  Agni::Borrow::Engine engine_;
  std::mutex lock;
  std::ofstream out;
  std::unordered_map<const Source*, std::string> hashes;
};

// One recovery per function (D201). D100: a refused (or rejected) body's units
// count too. `root_only` (D241): only units[0]'s functions are checked; the
// other units' replacement bits are final already, and nothing they call is in
// units[0] (nothing imports the root), so only the root's bits can still
// change.
bool check_borrow_functions(Program& program, uint64_t& work, bool root_only,
                            const PassReport* report,
                            const std::vector<size_t>* only_units = nullptr) {
  borrow_abort() = BorrowAbort::none;
  const auto* progress = report ? report->m_Progress : nullptr;
  const auto counters = report ? report->m_Work : OriginCounters{};
  const Agni::Borrow::BorrowOptions policy = ReadBorrowOptions();
  std::unique_ptr<BorrowLog> log;
  if (policy.m_LogDirectory && !policy.m_LogDirectory->empty()) {
    log =
        std::make_unique<BorrowLog>(*policy.m_LogDirectory, policy.m_Engine);
  }
  std::vector<uint8_t> visit_mask;
  if (only_units) {
    visit_mask.assign(program.units.size(), 0);
    for (const size_t u : *only_units) {
      if (u < visit_mask.size()) {
        visit_mask[u] = 1;
      }
    }
  }
  const auto visits = [&](size_t index) {
    if (only_units) {
      return index < visit_mask.size() && visit_mask[index] != 0;
    }
    if (root_only) {
      return index == 0;
    }
    return index < program.units.size() &&
           !program.units[index]->snapshot_hydrated;
  };
  std::vector<size_t> order;
  if (only_units) {
    order.reserve(only_units->size());
    for (const size_t u : program.order) {
      if (visits(u)) {
        order.push_back(u);
      }
    }
  } else if (root_only) {
    order = {0};
  } else {
    order.reserve(program.order.size());
    for (const size_t u : program.order) {
      if (visits(u)) {
        order.push_back(u);
      }
    }
  }
  // P2 b4: a summarized unit's plain bodies keep their recorded bits and are
  // not walked; a plain body that reports here is never summarized.
  auto* const summaries =
      (root_only || only_units) ? nullptr : program.body_summaries;
  if (summaries) {
    ApplySummaryBits(program);
  }
  const ReceiverViewLookup rv_lookup(program);
  const size_t rv_workers = FrontendWorkers(order.size());
  infer_receiver_views(program, rv_lookup, order, rv_workers);
  if (borrow_aborted()) {
    return false;
  }
  if (!root_only && !only_units) {
    // Count package-internal cross-unit receiver-view edges deterministically.
    uint64_t pkg_edges = 0;
    for (size_t u : order) {
      const auto& unit = *program.units[u];
      for (const auto& f : unit.module.functions) {
        if (f.inferred_receiver_view.active) {
          ++pkg_edges;
        }
      }
    }
    program.summary_view_edges = pkg_edges;
  }
  // One unit's bodies in order; `spent` sums their meter readings (saturating).
  std::vector<borrow_results::Edges> result_calls(program.units.size());
  const auto check_unit = [&](size_t index, uint64_t& spent, uint64_t* runs) {
    result_calls[index].clear();
    if (summaries && summaries->trace) {
      summaries->observations[index].borrow_reports.clear();
    }
    const auto add_work = [&] {
      spent = borrow_work() > UINT64_MAX - spent ? UINT64_MAX
                                                 : spent + borrow_work();
    };
    auto& unit = *program.units[index];
    const PassStep step(progress, unit.module.name);
    const bool skipped = summaries && summaries->Skips(index);
    auto check_fn = [&](Function& function) {
      if (function.c_abi == Function::CAbi::Extern || function.builtin ||
          (unit.shipped_std && function.lazy_body.m_End != 0)) {
        // R6a.1 / L5.3: no body; declaration-only std bodies leave lazy_body
        // unparsed.
        function.replaces_parameters.assign(function.parameters.size(), false);
        function.replacement_spans.assign(function.parameters.size(), Span{});
        return;
      }
      const bool plain = summaries && SummaryPlainFunction(function);
      if (plain && skipped && function.summary_skipped) {
        return;  // a4b: a skipped unit's copied bodies are still walked
      }
      const size_t first = unit.source->m_Diagnostics.size();
      const size_t warned = unit.source->m_Warnings.size();
      // A plain body that reports anything makes its unit unsummarizable (P2
      // b4).
      const auto taint = [&] {
        if (plain && (unit.source->m_Diagnostics.size() != first ||
                      unit.source->m_Warnings.size() != warned)) {
          summaries->tainted[index] = 1;
          if (summaries->trace) {
            summaries->observations[index].borrow_reports.push_back(&function);
          }
        }
      };
      Replay replay;
      recover_borrow(*unit.source, [&] {
        try_check_body(*unit.source, function, program, policy, runs, replay,
                       &rv_lookup, index, false, &result_calls[index]);
      });
      taint();
      add_work();
      if (log) {
        log->record(*unit.source, function, first, borrow_work(), replay);
      }
    };
    for (auto& function : unit.module.functions) {
      check_fn(function);
      if (borrow_aborted() || HasThreadBail()) {
        return;
      }
    }
    for (auto& function : unit.module.synthesized_methods) {
      check_fn(*function);
      if (borrow_aborted() || HasThreadBail()) {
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
  const PassScope stage(progress, AnalysisPass::Borrow, order.size());
  const size_t workers = FrontendWorkers(order.size());
  const bool parallel = workers > 1 && !log && !borrow_facts_sink() &&
                        !policy.m_Forced && !policy.m_LivenessReport &&
                        !ThreadScopesBound();
  bool done = false;
  if (parallel) {
    struct Mark {
      size_t diagnostics, warnings;
      uint8_t tainted;
      uint64_t runs = 0;
    };
    std::vector<Mark> marks;
    marks.reserve(order.size());
    for (size_t index : order) {
      const auto& source = *program.units[index]->source;
      marks.push_back({source.m_Diagnostics.size(), source.m_Warnings.size(),
                       summaries ? summaries->tainted[index] : uint8_t{0}});
    }
    std::vector<uint64_t> spent(order.size(), 0);
    // LPT scheduling: dispatch heaviest units first so large stdlib modules do
    // not straggle at the end of topological post-order; diagnostics and work
    // still adopt in exact `order`.
    std::vector<size_t> work_order(order.size());
    for (size_t i = 0; i < order.size(); ++i) {
      work_order[i] = i;
    }
    std::sort(work_order.begin(), work_order.end(), [&](size_t a, size_t b) {
      const auto& ua = *program.units[order[a]];
      const auto& ub = *program.units[order[b]];
      const size_t sa = ua.source ? ua.source->m_Text.size() : 0;
      const size_t sb = ub.source ? ub.source->m_Text.size() : 0;
      if (sa != sb) {
        return sa > sb;
      }
      return a < b;
    });
    const bool trace = counters.m_User || counters.m_Standard;
    std::atomic<bool> any_aborted{false};
    std::atomic<size_t> completed{0};
    RunFrontendPool(workers, order.size(), [&](size_t k) {
      const size_t i = work_order[k];
      // Publish worker counts only on success. A serial retry counts its own
      // runs, even if a worker ran on the coordinator's thread.
      uint64_t runs = 0;
      struct BailGuard {
        BailGuard() {
          borrow_abort() = BorrowAbort::none;
          ClearThreadBail();
        }
        ~BailGuard() {
          borrow_abort() = BorrowAbort::none;
          ClearThreadBail();
        }
      } const bail_guard;
      check_unit(order[i], spent[i], trace ? &runs : nullptr);
      if (borrow_aborted() || HasThreadBail()) {
        any_aborted.store(true, std::memory_order_relaxed);
        return false;
      }
      if (trace) marks[i].runs = runs;
      completed.fetch_add(1, std::memory_order_relaxed);
      return true;
    });
    done = !any_aborted.load(std::memory_order_relaxed) &&
           completed.load(std::memory_order_relaxed) == order.size();
    for (size_t i = 0; i < order.size(); ++i) {
      auto& source = *program.units[order[i]]->source;
      if (done) {
        AdoptFailures(source,
                       marks[i].diagnostics);  // renumbered in unit order
        if (auto* runs = RunCounter(program, order[i], counters)) {
          *runs += marks[i].runs;
        }
        work = spent[i] > UINT64_MAX - work ? UINT64_MAX : work + spent[i];
        continue;
      }
      source.m_Diagnostics.erase(
          source.m_Diagnostics.begin() +
              static_cast<std::ptrdiff_t>(marks[i].diagnostics),
          source.m_Diagnostics.end());
      source.m_Warnings.erase(source.m_Warnings.begin() +
                                static_cast<std::ptrdiff_t>(marks[i].warnings),
                            source.m_Warnings.end());
      if (summaries) {
        summaries->tainted[order[i]] = marks[i].tainted;
      }
    }
  }
  if (!done) {
    if (progress) {
      progress->Reset(order.size());  // The serial retry counts every unit again.
    }
    for (size_t index : order) {
      uint64_t spent = 0;
      struct Add {
        uint64_t& work;
        uint64_t& spent;
        ~Add() { work = spent > UINT64_MAX - work ? UINT64_MAX : work + spent; }
      } const add{work, spent};
      check_unit(index, spent, RunCounter(program, index, counters));
      if (borrow_aborted() || HasThreadBail()) {
        return false;
      }
    }
  }
  if (summaries && summaries->trace) {
    BodyEffects effects;
    effects.Add(SummaryEffect::kBorrowDiagnostic);
    for (auto& observation : summaries->observations) {
      for (const Function* function : observation.borrow_reports) {
        observation.Record(*function, effects);
      }
      observation.borrow_reports.clear();
    }
  }
  {
    // Result obligations can cross units, so meter the serial graph as
    // one pass at the normal per-pass ceiling, outside the body meters.
    const MeterPause saved;
    borrow_work() = 0;
    borrow_budget() = work_budget(UINT64_MAX, BorrowWorkScale());
    borrow_abort() = BorrowAbort::none;
    borrow_results::validate(program, result_calls, charge);
    if (borrow_abort() == BorrowAbort::work_budget) {
      borrow_abort() = BorrowAbort::none;
      fail_borrow(*program.units.front()->source, "E0002",
                  "generic result obligations exceed the borrow work budget",
                  {});
    }
    work = std::min(work, UINT64_MAX - borrow_work()) + borrow_work();
  }
  if (borrow_aborted()) {
    return false;
  }
  struct Caller {
    Function* function;
    size_t parameter;
    Span span;
  };
  struct CallerKeyHash {
    size_t operator()(
        const std::pair<std::string_view, size_t>& k) const noexcept {
      return std::hash<std::string_view>{}(k.first) ^
             (k.second * 0x9e3779b97f4a7c15ULL);
    }
  };
  std::unordered_map<std::pair<std::string_view, size_t>, std::vector<Caller>,
                     CallerKeyHash>
      callers;
  std::vector<std::pair<Function*, size_t>> pending;
  for (size_t index = 0; index < program.units.size(); ++index) {
    const auto& unit = program.units[index];
    auto note_edges = [&](Function& function) {
      for (size_t i = 0; i < function.replaces_parameters.size(); ++i) {
        if (function.replaces_parameters[i]) {
          pending.emplace_back(&function, i);
        }
      }
      if (!visits(index)) {
        return;
      }
      for (const auto& edge : function.replacement_calls) {
        callers[{std::string_view(edge.callee), edge.callee_parameter}]
            .push_back({&function, edge.parameter, edge.span});
      }
    };
    for (auto& function : unit->module.functions) {
      note_edges(function);
    }
    for (auto& function : unit->module.synthesized_methods) {
      note_edges(*function);
    }
  }
  // Every parameter bit changes at most once, including through mutually
  // recursive calls.
  for (size_t i = 0; i < pending.size(); ++i) {
    auto [callee, parameter] = pending[i];
    auto found = callers.find({std::string_view(callee->link_name), parameter});
    if (found == callers.end()) {
      continue;
    }
    for (const auto& caller : found->second) {
      if (!caller.function->replaces_parameters[caller.parameter]) {
        caller.function->replaces_parameters[caller.parameter] = true;
        caller.function->replacement_spans[caller.parameter] = caller.span;
        pending.emplace_back(caller.function, caller.parameter);
      }
    }
  }
  for (size_t index = 0; index < program.units.size(); ++index) {
    if (!visits(index)) {
      continue;
    }
    const auto& unit = program.units[index];
    for (const auto& function : unit->module.functions) {
      recover_borrow(*unit->source, [&] {
        if (!function.destructor_target.empty() &&
            !function.replaces_parameters.empty() &&
            function.replaces_parameters[0]) {
          fail_borrow(
              *unit->source, "E0210",
              "a destructor cannot replace the object being destroyed, "
              "including through a helper call",
              function.replacement_spans[0]);
        }
      });
      if (borrow_aborted()) {
        return false;
      }
    }
  }
  return true;
}
}  // namespace Agni::borrow_internal

namespace Agni {
using borrow_internal::borrow_abort;
using borrow_internal::BorrowAbort;
using borrow_internal::borrow_runs;
using borrow_internal::borrow_work;
using borrow_internal::check_borrow_functions;
using borrow_internal::fail_borrow;
using borrow_internal::ReceiverViewLookup;
using borrow_internal::recover_borrow;
using borrow_internal::Replay;
using borrow_internal::RunCounter;
using borrow_internal::try_check_body;

bool TryCheckFrameCancellation(Program& program, Source& source,
                               Function& function, OriginCounters counters) {
  const ReceiverViewLookup views(program);
  const auto unit = std::ranges::find_if(
      program.units, [&](const auto& u) { return u->source == &source; });
  Replay replay;
  const size_t index = static_cast<size_t>(unit - program.units.begin());
  const bool ok =
      try_check_body(source, function, program, ReadBorrowOptions(),
                     RunCounter(program, index, counters), replay, &views,
                     index, true);
  borrow_abort() = BorrowAbort::none;
  return ok;
}

void check_frame_cancellation(Program& program, Source& source,
                              Function& function, OriginCounters counters) {
  if (!TryCheckFrameCancellation(program, source, function, counters) &&
      CurrentThreadBail() != ThreadBailKind::Cancelled) {
    SetThreadBail(ThreadBailKind::Stop);
  }
}

static bool try_recheck_instance_borrows(
    Program& program, size_t unit, const Agni::Borrow::BorrowOptions& policy,
    Function& instance, const ReceiverViewLookup& views,
    uint64_t* work, OriginCounters counters) {
  auto& source = *program.units[unit]->source;
  const size_t first = source.m_Diagnostics.size();
  Replay replay;
  std::optional<Diagnostic> broken;
  borrow_work() = 0;
  recover_borrow(source, [&] {
    try_check_body(source, instance, program, policy,
                   RunCounter(program, unit, counters), replay, &views, unit);
  });
  borrow_abort() = BorrowAbort::none;
  if (work) {
    *work =
        borrow_work() > UINT64_MAX - *work ? UINT64_MAX : *work + borrow_work();
  }
  if (CurrentThreadBail() == ThreadBailKind::Cancelled) {
    source.m_Diagnostics.resize(first);
    return false;
  }
  if (source.m_Diagnostics.size() > first) {
    broken = source.m_Diagnostics[first];
    source.m_Diagnostics.resize(first);
  }
  if (broken) {
    fail_borrow(source, "E9000",
                "internal compiler error: instance '" + instance.link_name +
                    "' fails the borrow check its generic passed: " +
                    broken->m_Code + " " + broken->m_Message + "; please report",
                broken->m_Span);
    borrow_abort() = BorrowAbort::none;
    return false;
  }
  return true;
}

std::function<bool(size_t, Function&)> TryInstanceBorrowChecker(
    Program& program, uint64_t* work, OriginCounters counters) {
  // Receiver views apply even when the program has no Task effects. Index
  // callees once, as in check_borrow_functions, then use each instance's
  // defining unit for visibility.
  const auto views = std::make_shared<const ReceiverViewLookup>(program);
  return [&program, views, work, counters, policy = ReadBorrowOptions()](
             size_t unit, Function& instance) {
    return try_recheck_instance_borrows(program, unit, policy, instance, *views,
                                        work, counters);
  };
}

std::function<void(size_t, Function&)> instance_borrow_checker(
    Program& program, uint64_t* work, OriginCounters counters) {
  auto check = TryInstanceBorrowChecker(program, work, counters);
  return [check = std::move(check)](size_t unit, Function& instance) {
    if (!check(unit, instance) &&
        CurrentThreadBail() != ThreadBailKind::Cancelled) {
      SetThreadBail(ThreadBailKind::Stop);
    }
  };
}

bool TryCheckBorrows(Program& program, uint64_t& work, bool root_only,
                     BorrowFacts* facts, const PassReport* report) {
  // R3d.5 (D260): the facts sink for this check; one fact per site after the
  // fixpoints.
  struct Sink {
    BorrowFacts* facts;
    BorrowFacts*
        outer;  // a check nested in another one (or a test) gets its sink back
    explicit Sink(BorrowFacts* to) : facts(to), outer(borrow_facts_sink()) {
      borrow_facts_sink() = to;
    }
    Sink(const Sink&) = delete;
    Sink& operator=(const Sink&) = delete;
    ~Sink() {
      borrow_facts_sink() = outer;
      if (facts) {
        dedupe_borrow_facts(*facts);
      }
    }
  } const sink(facts);
  // The TypeFlags memos answer for this run only (types and traits are final
  // while it lasts).
  struct Run {
    Program& program;
    uint64_t outer;
    explicit Run(Program& p) : program(p), outer(p.borrow_run) {
      program.borrow_run = ++borrow_runs;
    }
    Run(const Run&) = delete;
    Run& operator=(const Run&) = delete;
    ~Run() { program.borrow_run = outer; }
  } const run(program);
  // Diagnostics reach the entry source once, in report order (D202); any error
  // stops the build after every function was checked.
  auto& entry = *program.units[0]->source;
  const size_t entry_start = entry.m_Diagnostics.size();
  std::vector<std::pair<const Source*, size_t>> starts;
  starts.reserve(program.units.size());
  for (const auto& unit : program.units) {
    starts.emplace_back(unit->source, unit->source->m_Diagnostics.size());
  }
  if (!root_only) {
    program.borrows_checked = false;
  }
  const bool ok = check_borrow_functions(
      program, work, root_only && program.borrows_checked, report);
  borrow_abort() = BorrowAbort::none;
  if (ok) {
    program.borrows_checked = true;
  }
  MergeDiagnostics(entry, entry_start, starts);
  SpellItemPaths(program, entry, entry_start);
  return ok && entry.m_Diagnostics.size() <= entry_start;
}

void check_borrows(Program& program, uint64_t& work, bool root_only,
                   BorrowFacts* facts, const PassReport* report) {
  if (!TryCheckBorrows(program, work, root_only, facts, report) &&
      CurrentThreadBail() != ThreadBailKind::Cancelled) {
    SetThreadBail(ThreadBailKind::Stop);
  }
}

bool TryCheckBorrowsUnits(Program& program, const std::vector<size_t>& units,
                          uint64_t& work, const PassReport* report) {
  if (units.empty() || program.units.empty()) {
    return true;
  }
  struct Run {
    Program& program;
    uint64_t outer;
    explicit Run(Program& p) : program(p), outer(p.borrow_run) {
      program.borrow_run = ++borrow_runs;
    }
    Run(const Run&) = delete;
    Run& operator=(const Run&) = delete;
    ~Run() { program.borrow_run = outer; }
  } const run(program);
  auto& entry = *program.units[0]->source;
  const size_t entry_start = entry.m_Diagnostics.size();
  std::vector<std::pair<const Source*, size_t>> starts;
  starts.reserve(program.units.size());
  for (const auto& unit : program.units) {
    starts.emplace_back(unit->source, unit->source->m_Diagnostics.size());
  }
  const bool ok = check_borrow_functions(program, work, false, report, &units);
  borrow_abort() = BorrowAbort::none;
  MergeDiagnostics(entry, entry_start, starts);
  SpellItemPaths(program, entry, entry_start);
  return ok && entry.m_Diagnostics.size() <= entry_start;
}

void check_borrows_units(Program& program, const std::vector<size_t>& units,
                         uint64_t& work, const PassReport* report) {
  if (!TryCheckBorrowsUnits(program, units, work, report) &&
      CurrentThreadBail() != ThreadBailKind::Cancelled) {
    SetThreadBail(ThreadBailKind::Stop);
  }
}
}  // namespace Agni
