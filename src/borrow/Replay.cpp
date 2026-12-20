#include "borrow/Replay.hpp"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <vector>

#include "borrow/Engine.hpp"
#include "borrow/Facts.hpp"
#include "borrow/options/BorrowOptions.hpp"
#include "borrow/Results.hpp"
#include "borrow/Work.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "diagnostics/Recovery.hpp"
#include "model/Function.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "source/SourceFile.hpp"

namespace Agni::borrow_internal {

// Activates this thread's TypeFlags memo for the body checks of a check_borrows
// run.
class TypeFlagsScope {
  TypeFlagsMemo* outer = active_type_flags;

 public:
  explicit TypeFlagsScope(const Program& program) {
    if (program.borrow_run == 0 ||
        (outer && type_flags_run(*outer) != program.borrow_run)) {
      active_type_flags =
          nullptr;  // outside a run, or nested in another program's
      return;
    }
    if (outer) {
      return;  // nested in this run's own scope
    }
    active_type_flags = type_flags_for_run(program.borrow_run);
  }
  TypeFlagsScope(const TypeFlagsScope&) = delete;
  TypeFlagsScope& operator=(const TypeFlagsScope&) = delete;
  ~TypeFlagsScope() { active_type_flags = outer; }
};

uint64_t elapsed_micros(std::chrono::steady_clock::time_point start) {
  return static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::microseconds>(
          std::chrono::steady_clock::now() - start)
          .count());
}
bool try_check_body(Source& source, Function& function, Program& program,
                    const Agni::Borrow::BorrowOptions& policy,
                    uint64_t* run_counter, Replay& replay,
                    const ReceiverViewLookup* receiver_views,
                    size_t current_unit, bool cancellation,
                    borrow_results::Edges* result_calls) {
  const TypeFlagsScope flags_scope(program);
  const Agni::Borrow::Engine engine = policy.m_Engine;
  const size_t first = source.m_Diagnostics.size();
  // The facts sink's sizes before the body, so a replay can drop the sparse
  // run's facts.
  struct FactsMark {
    BorrowFacts* facts = borrow_facts_sink();
    size_t moves = facts ? facts->moves.size() : 0,
           loans = facts ? facts->loans.size() : 0,
           uses = facts ? facts->uses.size() : 0;
    void cut() const {
      if (facts) {
        facts->moves.erase(
            facts->moves.begin() + static_cast<std::ptrdiff_t>(moves),
            facts->moves.end());
        facts->loans.erase(
            facts->loans.begin() + static_cast<std::ptrdiff_t>(loans),
            facts->loans.end());
        facts->uses.erase(
            facts->uses.begin() + static_cast<std::ptrdiff_t>(uses),
            facts->uses.end());
      }
    }
  } const mark;
  if (policy.UseDenseForSmallBody(function.span.m_End - function.span.m_Start)) {
    borrow_abort() = BorrowAbort::none;
    BorrowChecker(source, function, program, policy,
                  Agni::Borrow::Engine::Dense, 0,
                  receiver_views, current_unit, result_calls)
        .run(cancellation, run_counter);
    if (!borrow_aborted()) {
      replay.small = true;
      return true;
    }
    if (source.m_Diagnostics.size() <= first ||
        LastFailure().m_Source != &source ||
        source.m_Diagnostics[first].m_Code != "E0002") {
      replay.small = true;
      return false;  // the dense verdict is the oracle's: the body's result
    }
    // Dense out of budget: the sparse run below decides, on a fresh meter (the
    // log keeps only the sparse units; the refused dense attempt is bounded by
    // one budget).
    source.m_Diagnostics.erase(
        source.m_Diagnostics.begin() + static_cast<std::ptrdiff_t>(first),
        source.m_Diagnostics.end());
    mark.cut();
  }
  borrow_abort() = BorrowAbort::none;
  BorrowChecker(source, function, program, policy, engine, 0, receiver_views,
                current_unit, result_calls)
      .run(cancellation, run_counter);
  if (!borrow_aborted()) {
    return true;
  }
  if (borrow_abort() != BorrowAbort::addressed_miss) {
    if (engine != Agni::Borrow::Engine::Sparse ||
        source.m_Diagnostics.size() <= first ||
        LastFailure().m_Source != &source ||
        source.m_Diagnostics[first].m_Code == "E0002" ||
        (source.m_Diagnostics[first].m_Code == "E9000" &&
         policy.m_Fault != Agni::Borrow::Fault::Replay &&
         policy.m_Fault != Agni::Borrow::Fault::ReplayStop)) {
      return false;
    }
  }
  if (borrow_abort() == BorrowAbort::addressed_miss) {
    borrow_abort() = BorrowAbort::none;
    // D188: the dense rerun's result is the body's whole result (verdict,
    // diagnostics, facts). D403: it gets the full per-body budget once (a fresh
    // meter, not D184's shared one), so a body the dense engine alone accepts
    // is never refused for the sparse run's partial work; total <= 2 budgets,
    // still bounded. The log keeps both runs' units.
    source.m_Diagnostics.erase(
        source.m_Diagnostics.begin() + static_cast<std::ptrdiff_t>(first),
        source.m_Diagnostics.end());
    mark.cut();
    replay.addressed_miss = true;
    // The sparse partial joins the meter on every exit, a rerun that rejects
    // (Stop, E0002 included) too: the log's units are both runs' either way.
    struct Carry {
      uint64_t partial = borrow_work();
      Carry() = default;
      Carry(const Carry&) = delete;
      Carry& operator=(const Carry&) = delete;
      ~Carry() {
        borrow_work() = std::min(borrow_work(), UINT64_MAX - partial) + partial;
      }
    } const carry;
    replay.miss_partial = carry.partial;
    BorrowChecker rerun(source, function, program, policy,
                        Agni::Borrow::Engine::Dense, 0,
                        receiver_views, current_unit, result_calls);
    rerun.after_addressed_miss();
    rerun.run(cancellation, run_counter);
    return !borrow_aborted();
  }
  const auto offset = static_cast<std::ptrdiff_t>(first);
  std::vector<Diagnostic> sparse(source.m_Diagnostics.begin() + offset,
                                 source.m_Diagnostics.end());
  source.m_Diagnostics.erase(source.m_Diagnostics.begin() + offset,
                           source.m_Diagnostics.end());
  mark.cut();
  replay.sparse_first = sparse.front();
  replay.sparse_units = borrow_work();
  const auto start = std::chrono::steady_clock::now();
  // The replay continues the sparse run's meter (one budget per body, not two).
  // A replay that runs out of it keeps the sparse diagnostics: the body is
  // rejected either way, and the sparse error is real, where E0002 would only
  // say the diagnostic got too expensive; the borrow log records the cut
  // ("out":true). Any other Stop (E9000 from a check hook, a failure in another
  // source) is the replay's own verdict and propagates unchanged; a Stop that
  // added nothing here gets the sparse diagnostics back, so the rejected body
  // keeps one.
  if (policy.m_Fault == Agni::Borrow::Fault::ReplayStop) {
    replay.micros = elapsed_micros(start);
    source.m_Diagnostics.insert(source.m_Diagnostics.end(), sparse.begin(),
                              sparse.end());
    record_stop();
    return false;
  }
  borrow_abort() = BorrowAbort::none;
  BorrowChecker(source, function, program, policy,
                Agni::Borrow::Engine::Dense,
                replay.sparse_units, receiver_views, current_unit,
                result_calls)
      .run(cancellation, run_counter);
  if (borrow_aborted()) {
    if (source.m_Diagnostics.size() <= first ||
        LastFailure().m_Source != &source ||
        source.m_Diagnostics[first].m_Code != "E0002") {
      replay.micros = elapsed_micros(start);
      if (source.m_Diagnostics.size() <= first) {
        source.m_Diagnostics.insert(source.m_Diagnostics.end(), sparse.begin(),
                                  sparse.end());
      }
      return false;
    }
    source.m_Diagnostics.erase(source.m_Diagnostics.begin() + offset,
                             source.m_Diagnostics.end());
    replay.out_of_budget = true;
  }
  replay.micros = elapsed_micros(start);
  source.m_Diagnostics.insert(source.m_Diagnostics.end(), sparse.begin(),
                            sparse.end());
  record_stop();
  return false;
}

void check_body(Source& source, Function& function, Program& program,
                const Agni::Borrow::BorrowOptions& policy, uint64_t* run_counter,
                Replay& replay, const ReceiverViewLookup* receiver_views,
                size_t current_unit, bool cancellation,
                borrow_results::Edges* result_calls) {
  if (!try_check_body(source, function, program, policy, run_counter, replay,
                      receiver_views, current_unit, cancellation,
                      result_calls)) {
    SetThreadBail(ThreadBailKind::Stop);
  }
}

}  // namespace Agni::borrow_internal
