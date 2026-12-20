#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <vector>

#include "borrow/Engine.hpp"
#include "borrow/FlowState.hpp"
#include "borrow/LoanSet.hpp"
#include "borrow/options/BorrowOptions.hpp"
#include "borrow/PlaceIndex.hpp"
#include "borrow/Places.hpp"
#include "borrow/Sparse.hpp"
#include "borrow/Ssa.hpp"
#include "borrow/Undo.hpp"
#include "borrow/Work.hpp"
#include "diagnostic_rules.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"

namespace Agni::borrow_internal {

void BorrowChecker::exit_drop(const State& state, uint32_t h, uint32_t c,
                              uint32_t point, uint64_t& walked,
                              IdSet& dropped) {
  const auto plain = liveness->full_plain(h);
  if (plain.begin() == plain.end()) {
    return;  // nothing live through h outside A: no walk, no entry (as before
             // the memo)
  }
  const uint64_t key = (uint64_t{h} << 32) | c;
  auto found = exit_memo.find(key);
  if (found == exit_memo.end()) {
    IdSet dead;
    uint64_t ids = 0;
    uint64_t held = 0;
    for (const int id : plain) {
      ++ids;
      if (!liveness->live(id, c)) {
        dead.insert(id);
        ++held;
      }
    }
    walked += std::max<uint64_t>(ids, 1);
    ++exit_misses;
    borrow_undo::note_value(exit_memo_ids);
    borrow_undo::note_fill(exit_memo, key);
    exit_memo_ids += std::max<uint64_t>(held, 1);
    found = exit_memo.emplace(key, dead).first;
  } else {
    ++walked;
    ++exit_hits;
  }
  const IdSet& dead = found->second;
  if (close_check()) {  // D == the explicit filter at the point (D187
                        // exactness)
    IdSet explicit_dead;
    for (const int id : plain) {
      if (!liveness->live(id, point)) {
        explicit_dead.insert(id);
      }
    }
    if (!(explicit_dead == dead)) {
      fail_borrow(
          source, "E9000",
          "internal error: exit memo differs from the explicit drops",
          function.span);
      return;
    }
  }
  if (dead.empty()) {
    return;
  }
  if (borrow_sparse::writes()) {  // static-defs write log: one death per
                                  // dropped holder
    for (const int id : dead) {
      const auto* local = state.local(id);
      if (local && !local->value.references.empty() &&
          state.borrowers().contains(id)) {
        borrow_sparse::died(id);
      }
    }
  }
  dropped.merge(
      dead);  // prune's one index minus (a unite with an empty set is free)
}

void BorrowChecker::prune(State& state, uint32_t point) {
  SiteScope site_scope(Site::version);
  if (point == borrow_ssa::none) {
    return;  // L7.7: `defer` statements prune at the enclosing exit's
             // Step::Prune
  }
  if (state.borrowers().empty()) {
    state.clear_touched();
    return;
  }
  IdSet dropped;
  uint64_t walked = 0;
  auto visit = [&](int id) {
    ++walked;
    if (liveness->live(id, point)) {
      return;
    }
    const auto* local = state.local(id);
    // D404: a stale holder (sparse, outside A, already dropped from the index)
    // is what the old clear left behind: nothing to drop. Re-dropping it per
    // later death / touch cost IdSet inserts + index minus (chain +5% units).
    if (local && !local->value.references.empty() &&
        (engine != Agni::Borrow::Engine::Sparse || liveness->addressed(id) ||
         state.borrowers().contains(id))) {
      // sp6d4 (D186): the sparse engine drops a holder outside A from the index
      // only; its references stay as stale storage the view masks (unite,
      // local_mut, ==), so the trie is not unshared per death. A loan root (A)
      // keeps the clear: loan paths read its references without the index.
      if (engine != Agni::Borrow::Engine::Sparse || liveness->addressed(id)) {
        state.local_mut(id).value.references.clear();
      }
      borrow_sparse::died(id);
      dropped.insert(id);
    } else if (state.borrowers().contains(id)) {
      dropped.insert(id);
    }
  };
  if (point == borrow_ssa::none) {
    for (const int id : state.borrowers()) {
      visit(id);
    }
  } else {
    liveness->for_each_edge_death(point, visit);
    liveness->for_each_exit(point, [&](uint32_t h, uint32_t c) {
      // Dense clears each dead holder; an operand prune logs its drops
      // (prune_log): both walk the plain list per id. Sparse elsewhere: the
      // memo (sp6d5).
      if (engine != Agni::Borrow::Engine::Sparse || prune_log) {
        for (const int id : liveness->full_plain(h)) {
          visit(id);
        }
      } else {
        exit_drop(state, h, c, point, walked, dropped);
      }
      for (const int id : liveness->full_addressed(h)) {
        visit(id);
      }
    });
    for (const int id : state.touched()) {
      visit(id);
    }
  }
  state.clear_touched();
  charge(walked);
  prune_scans += walked;
  if (!dropped.empty()) {
    state.drop_borrowers(dropped);
    if (prune_log) {
      prune_log->insert(prune_log->end(), dropped.begin(), dropped.end());
    }
  }
  if (close_check()) {
    for (const int id : state.borrowers()) {
      const auto* local = state.local(id);
      if (local && !local->value.references.empty() &&
          !liveness->live(id, point)) {
        fail_borrow(source, "E9000",
                    "internal error: prune kept a dead holder: " +
                        root_name(local_root(id)),
                    function.span);
        return;
      }
    }
  }
}

void BorrowChecker::close(State& state, int level, const int* symbols,
                          size_t count) {
  SiteScope site_scope(Site::version);
  if (borrow_aborted() || !state.reachable()) {
    return;
  }
  state.drop_deferred_if(
      [&](const Deferred& action) { return action.scope >= level; });
  bool loaned = false;
  IdSet holders, results;     // erased locals in the holder / pending index
  std::vector<Root> closing;  // sp6g2: the close C candidates' roots
  for (size_t i = 0; i < count; ++i) {
    const int id = symbols[i];
    const auto* local = state.local(id);
    if (!local || local->scope < level) {
      continue;
    }
    if (!local->pending_results.empty()) {
      if (any_result(local->type, local->pending_results)) {
        fail_borrow(source, "E0301",
                    "a result leaves its scope without being handled or "
                    "explicitly discarded",
                    function.span);
        return;
      }
      if (abandon_paths(local->type, local->pending_results)) {
        fail_linear(*local,
                    "a linear value leaves its scope without being consumed",
                    function.span, id, "leave-scope");
        return;
      }
    }
    drop_access(*local, state, std::nullopt);
    if (borrow_aborted()) {
      return;
    }
    loaned = loaned || place_index.loaned(local_root(id));
    if (h_side()) {
      closing.push_back(local_root(id));
    }
    state.erase_local(id);
    if (state.borrowers().contains(id)) {
      holders.insert(id);
    }
    if (state.pending().contains(id)) {
      results.insert(id);
    }
  }
  if (!holders.empty()) {  // one difference, not one erase per closing local
    state.drop_borrowers(holders);
  }
  if (!results.empty()) {
    state.drop_pending(results);
  }
  state.clear_held();
  if (!region_checks) {
    return;  // phase 1 (sparse): the E0204 scan and its hook run in phase 2
  }
  if (!loaned) {
    // No loan into a closing local, so none can outlive it. This relies on the
    // scope lists: every root still in the state at `level` is one of `symbols`
    // (inner scopes closed theirs; temporaries and arm payloads are listed too,
    // Notes a4). The test hook re-runs the full scan and turns a skipped E0204
    // into an internal error.
    if (close_check()) {
      close_check_scan(state, level, symbols, count);
      if (borrow_aborted()) {
        return;
      }
    }
    if (h_side() && sparse_crosscheck()) {
      // sp6g3 review nit: the hook no longer runs outliving_loan, so the H == C
      // compare it ran there is kept here: the shortcut's answer (none) ==
      // close C.
      MeterPause pause;
      if (outliving_c(state, level, closing) != nullptr) {
        fail_borrow(
            source, "E9000",
            "internal error: the close C query differs from the "
            "no-loan shortcut (outliving loan)",
            function.span);
      }
    }
    return;
  }
  const auto* outliving = outliving_loan(state, level, closing);
  if (borrow_aborted()) {
    return;
  }
  if (outliving) {
    fail_borrow_rule(
        source, diagnostic_rules::borrow_storage_escape, outliving->span,
        "a reference would outlive its source storage", "retain-reference",
        "Keep the owner alive until the last use of this reference.", {},
        {{"loan", outliving->span,
          "this borrow survives the end of its source scope"}});
  }
}

void BorrowChecker::close_check_scan(const State& state, int level,
                                     const int* symbols, size_t count) {
  for (const int id : h_side() ? active_h(state) : active(state).all) {
    if (borrow_aborted()) {
      return;
    }
    const auto& loan = loans.at(static_cast<size_t>(id));
    auto root = root_scopes.find(loan.path.root);
    if (root == root_scopes.end() || root->second < level) {
      continue;
    }
    if (loan.path.root.is_local()) {
      const int symbol = loan.path.root.symbol();
      if (!state.local(symbol) &&
          std::find(symbols, symbols + count, symbol) == symbols + count) {
        continue;  // closed earlier: dead storage, its escape store raises
                   // E0204
      }
    }
    fail_borrow(
        source, "E9000",
        "internal error: scope close skipped a loan that outlives its storage "
        "(root '" +
            root_name(loan.path.root) + "')",
        function.span);
    return;
  }
}

const Loan* BorrowChecker::outliving_loan(const State& state, int level,
                                          const std::vector<Root>& closing) {
  auto h_query = [&]() -> const Loan* {
    for (const int id : h_side() ? active_h(state) : active(state).all) {
      if (work_stopped()) {
        return nullptr;
      }
      charge(1);
      if (work_stopped()) {
        return nullptr;
      }
      const auto& loan = loans.at(static_cast<size_t>(id));
      auto root = root_scopes.find(loan.path.root);
      if (root != root_scopes.end() && root->second >= level) {
        return &loan;
      }
    }
    return nullptr;
  };
  if (!h_side()) {
    return h_query();
  }
  // sp6g3b: H and C dovetailed, the first done decides.
  const Loan* found =
      dovetail(h_query, [&] { return outliving_c(state, level, closing); });
  if (borrow_aborted()) {
    return nullptr;
  }
  if (sparse_crosscheck()) {
    MeterPause pause;
    if (h_query() != found || outliving_c(state, level, closing) != found) {
      if (!borrow_aborted()) {
        fail_borrow(
            source, "E9000",
            "internal error: the close C query differs from the H query "
            "(outliving loan)",
            function.span);
      }
      return nullptr;
    }
  }
  return found;
}

}  // namespace Agni::borrow_internal
