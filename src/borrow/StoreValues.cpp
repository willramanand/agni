#include <cstddef>
#include <utility>

#include "borrow/Engine.hpp"
#include "borrow/FlowState.hpp"
#include "borrow/LoanSet.hpp"
#include "borrow/options/BorrowOptions.hpp"
#include "borrow/Places.hpp"
#include "borrow/Work.hpp"
#include "diagnostic_rules.hpp"
#include "model/Type.hpp"
#include "source/Span.hpp"

namespace Agni::borrow_internal {

void BorrowChecker::store(State& state, int id, Type type, Value value,
                          int level, Span span, bool temp_store) {
  SiteScope site_scope(Site::version);
  if (borrow_aborted() || !state.reachable()) {
    return;
  }
  if (h_side()) {
    // sp6f2: the region's escape summary decides; a hit replays the
    // per-reference scan, which raises the exact diagnostic (first reference,
    // first rule). Raising nothing = E9000.
    if (region_checks) {
      const auto summary = escape_of(value.references);
      if (borrow_aborted()) {
        return;
      }
      const bool escape_only = !summary.temp_resource && !summary.temp_root;
      const bool hit = summary.temp_resource || summary.temp_root ||
                       summary.max_scope > level;
      if (hit && escape_only && policy.m_Fault == Agni::Borrow::Fault::Close &&
          !close_fault_store) {
        close_fault_store = span.m_Start;
      }
      if (hit && !(escape_only && policy.m_Fault == Agni::Borrow::Fault::Close &&
                   close_fault_store == span.m_Start)) {
        store_scan(value.references.check(), level, span, temp_store);
        if (borrow_aborted()) {
          return;
        }
        if (!temp_store || summary.max_scope > level) {
          fail_borrow(
              source, "E9000",
              "internal error: the replay of a store check raised nothing",
              span);
          return;
        }
      }
    }
  } else {
    store_scan(region_checks ? value.references.check() : no_loans(), level,
               span, temp_store);
    if (borrow_aborted()) {
      return;
    }
  }
  store_value(state, id, std::move(type), std::move(value), level);
}

void BorrowChecker::store_scan(const LoanSet& checked, int level, Span span,
                               bool temp_store) {
  charge(checked.size());  // one unit per reference checked
  for (const auto& reference : checked) {
    if (borrow_aborted()) {
      return;
    }
    const auto& path = loans.at(static_cast<size_t>(reference.loan)).path;
    // D2.6 (L-OWN.4a): a temporary stored into a later temporary of the same
    // full expression drops after it in LIFO statement cleanup order.
    const bool same_full_expr_temp =
        temp_store && active_temporary_root(path.root);
    if (!same_full_expr_temp && temporary_resources.contains(path.root)) {
      fail_borrow_rule(
          source, diagnostic_rules::temporary_loan, span,
          "bind the owning temporary before retaining a loan into it",
          "retain-reference",
          "The checker cannot keep a temporary owner alive for this loan. "
          "Name the owner first and borrow from that local.",
          {},
          {{"loan", loans.at(static_cast<size_t>(reference.loan)).span,
            "this reference borrows from a temporary owner"}});
      return;
    }
    if (!same_full_expr_temp && temporary_roots.contains(path.root)) {
      fail_borrow_rule(
          source, diagnostic_rules::borrow_temporary_receiver, span,
          "a retained reference cannot borrow a temporary receiver",
          "retain-reference",
          "Bind the receiver to a local that outlives the retained reference.",
          {},
          {{"loan", loans.at(static_cast<size_t>(reference.loan)).span,
            "the borrowed value originates here"}});
      return;
    }
    auto root = root_scopes.find(path.root);
    if (root != root_scopes.end() && root->second > level) {
      fail_borrow_rule(
          source, diagnostic_rules::borrow_storage_escape, span,
          "a reference cannot escape the lifetime of its source storage",
          "retain-reference",
          "Keep the owner alive until the last use of this reference.", {},
          {{"loan", loans.at(static_cast<size_t>(reference.loan)).span,
            "the borrowed value originates here"}});
      return;
    }
  }
}

void BorrowChecker::scoped_spawn_scan(const LoanSet& checked, Span span,
                                      bool spawn_own_scope) {
  for (const auto& reference : checked) {
    const auto& path = loans.at(static_cast<size_t>(reference.loan)).path;
    if (temporary_resources.contains(path.root) ||
        temporary_roots.contains(path.root)) {
      fail_borrow_rule(
          source, diagnostic_rules::borrow_scope_escape, span,
          "a scoped thread cannot borrow a temporary (S1)", "start-scoped-task",
          "Borrow from outside the scope body so the owner lives until all "
          "tasks join.",
          {},
          {{"loan", loans.at(static_cast<size_t>(reference.loan)).span,
            "the borrowed value originates here"}});
      return;
    }
    if (path.root.is_local()) {
      fail_borrow_rule(
          source, diagnostic_rules::borrow_scope_escape, span,
          "a scoped thread may borrow only what lives outside the scope body "
          "(S1): this closure borrows a local of the body, which dies before "
          "the scope joins; move it in with `fn [move x](..)`",
          "start-scoped-task",
          "Borrow from outside the scope body so the owner lives until all "
          "tasks join.",
          {},
          {{"loan", loans.at(static_cast<size_t>(reference.loan)).span,
            "the borrowed value originates here"}});
      return;
    }
    if (path.root.is_parameter() && !spawn_own_scope) {
      fail_borrow_rule(
          source, diagnostic_rules::borrow_scoped_input, span,
          "a scoped thread may borrow only in the closure given to "
          "`thread::scope` (S1): here the borrowed input may end before the "
          "scope joins; start it there or move the values in",
          "start-scoped-task",
          "Start the task directly in the scope body or pass owned data.", {},
          {{"loan", loans.at(static_cast<size_t>(reference.loan)).span,
            "the borrowed value originates here"}});
      return;
    }
  }
}

void BorrowChecker::defer_scan(const LoanSet& checked, Span span) {
  for (const auto& reference : checked) {
    const auto& path = loans.at(static_cast<size_t>(reference.loan)).path;
    if (temporary_resources.contains(path.root)) {
      fail_borrow_rule(
          source, diagnostic_rules::deferred_loan, span,
          "bind the owning receiver/temporary before deferring a loan into it",
          "defer-call",
          "The loan must last until the deferred call. Declare the owner "
          "before "
          "the defer and borrow from it.",
          {},
          {{"loan", loans.at(static_cast<size_t>(reference.loan)).span,
            "the deferred call would borrow this temporary"}});
      return;
    }
    if (temporary_roots.contains(path.root)) {
      fail_borrow_rule(
          source, diagnostic_rules::borrow_deferred_temporary, span,
          "a deferred reference cannot borrow a temporary receiver",
          "defer-call",
          "Bind the receiver before deferring the call and keep it "
          "alive until the block exits.",
          {},
          {{"loan", loans.at(static_cast<size_t>(reference.loan)).span,
            "the borrowed value originates here"}});
      return;
    }
  }
}

void BorrowChecker::store_value(State& state, int id, Type type, Value value,
                                int level) {
  SiteScope site_scope(Site::version);
  value.moves.clear();
  // Mutable callees can change scalar optional storage. Do not retain stale tag
  // facts.
  if (!type.contains_borrow() && !generic_results.tracks(type)) {
    value = unknown(type);
  }
  auto pending = value.results;
  if (!value.references.empty()) {
    state.add_borrower(id);
    state.touch(id);
    note_holder(value.references, id, Agni::Borrow::NoteSite::Store);
  }
  if (!pending.empty()) {
    state.add_pending(id);
  }
  state.set_local(id, {Local::Ready,
                       std::move(type),
                       std::move(value),
                       level,
                       Local::unknown_executor,
                       std::move(pending),
                       {}});
  if (auto [at, added] = root_scopes.try_emplace(local_root(id), level);
      added || at->second != level) {
    at->second = level;
    ++scope_version;
  }
}

}  // namespace Agni::borrow_internal
