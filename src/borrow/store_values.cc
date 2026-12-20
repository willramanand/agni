#include "borrow/engine.h"

#include <cstddef>
#include <stdexcept>
#include <utility>

#include "borrow/flow_state.h"
#include "borrow/loan_set.h"
#include "borrow/options.h"
#include "borrow/places.h"
#include "borrow/work.h"
#include "diagnostic_rules.hpp"
#include "model/type.h"
#include "source/source_file.h"
#include "source/span.h"

namespace crux::borrow_internal {

void BorrowChecker::store(State& state, int id, Type type, Value value, int level, Span span,
           bool temp_store) {
    SiteScope site_scope(Site::version);
    if (!state.reachable()) {
        return;
    }
    if (h_side()) {
        // sp6f2: the region's escape summary decides; a hit replays the per-reference scan,
        // which raises the exact diagnostic (first reference, first rule). Raising nothing
        // = E9000.
        if (region_checks) {
            const auto summary = escape_of(value.references);
            const bool escape_only = !summary.temp_resource && !summary.temp_root;
            const bool hit =
                summary.temp_resource || summary.temp_root || summary.max_scope > level;
            if (hit && escape_only && sparse_fault() == Fault::close && !close_fault_store) {
                close_fault_store = span.start;
            }
            if (hit && !(escape_only && sparse_fault() == Fault::close &&
                         close_fault_store == span.start)) {
                store_scan(value.references.check(), level, span, temp_store);
                if (!temp_store || summary.max_scope > level) {
                    throw std::logic_error(
                        "internal error: the replay of a store check raised nothing");
                }
            }
        }
    } else {
        store_scan(region_checks ? value.references.check() : no_loans(), level, span,
                   temp_store);
    }
    store_value(state, id, std::move(type), std::move(value), level);
}

void BorrowChecker::store_scan(const LoanSet& checked, int level, Span span, bool temp_store) {
    charge(checked.size()); // one unit per reference checked
    for (const auto& reference : checked) {
        const auto& path = loans.at(static_cast<size_t>(reference.loan)).path;
        // D2.6 (L-OWN.4a): a temporary stored into a later temporary of the same
        // full expression drops after it in LIFO statement cleanup order.
        const bool same_full_expr_temp = temp_store && active_temporary_root(path.root);
        if (!same_full_expr_temp && temporary_resources.contains(path.root)) {
            diagnostic_rules::fail(
                source, diagnostic_rules::temporary_loan, span,
                "bind the owning temporary before retaining a loan into it", "retain-reference",
                "The checker cannot keep a temporary owner alive for this loan. "
                "Name the owner first and borrow from that local.",
                {},
                {{"loan", loans.at(static_cast<size_t>(reference.loan)).span,
                  "this reference borrows from a temporary owner"}});
        }
        if (!same_full_expr_temp && temporary_roots.contains(path.root)) {
            diagnostic_rules::fail(
                source, diagnostic_rules::borrow_temporary_receiver, span,
                "a retained reference cannot borrow a temporary receiver", "retain-reference",
                "Bind the receiver to a local that outlives the retained reference.", {},
                {{"loan", loans.at(static_cast<size_t>(reference.loan)).span,
                  "the borrowed value originates here"}});
        }
        auto root = root_scopes.find(path.root);
        if (root != root_scopes.end() && root->second > level) {
            diagnostic_rules::fail(
                source, diagnostic_rules::borrow_storage_escape, span,
                "a reference cannot escape the lifetime of its source storage",
                "retain-reference",
                "Keep the owner alive until the last use of this reference.", {},
                {{"loan", loans.at(static_cast<size_t>(reference.loan)).span,
                  "the borrowed value originates here"}});
        }
    }
}

void BorrowChecker::scoped_spawn_scan(const LoanSet& checked, Span span, bool spawn_own_scope) {
    for (const auto& reference : checked) {
        const auto& path = loans.at(static_cast<size_t>(reference.loan)).path;
        if (temporary_resources.contains(path.root) || temporary_roots.contains(path.root)) {
            diagnostic_rules::fail(
                source, diagnostic_rules::borrow_scope_escape, span,
                "a scoped thread cannot borrow a temporary (S1)", "start-scoped-task",
                "Borrow from outside the scope body so the owner lives until all tasks join.",
                {},
                {{"loan", loans.at(static_cast<size_t>(reference.loan)).span,
                  "the borrowed value originates here"}});
        }
        if (path.root.is_local()) {
            diagnostic_rules::fail(
                source, diagnostic_rules::borrow_scope_escape, span,
                "a scoped thread may borrow only what lives outside the scope body "
                "(S1): this closure borrows a local of the body, which dies before "
                "the scope joins; move it in with `fn [move x](..)`",
                "start-scoped-task",
                "Borrow from outside the scope body so the owner lives until all tasks join.",
                {},
                {{"loan", loans.at(static_cast<size_t>(reference.loan)).span,
                  "the borrowed value originates here"}});
        }
        if (path.root.is_parameter() && !spawn_own_scope) {
            diagnostic_rules::fail(
                source, diagnostic_rules::borrow_scoped_input, span,
                "a scoped thread may borrow only in the closure given to "
                "`thread::scope` (S1): here the borrowed input may end before the "
                "scope joins; start it there or move the values in",
                "start-scoped-task",
                "Start the task directly in the scope body or pass owned data.", {},
                {{"loan", loans.at(static_cast<size_t>(reference.loan)).span,
                  "the borrowed value originates here"}});
        }
    }
}

void BorrowChecker::defer_scan(const LoanSet& checked, Span span) {
    for (const auto& reference : checked) {
        const auto& path = loans.at(static_cast<size_t>(reference.loan)).path;
        if (temporary_resources.contains(path.root)) {
            diagnostic_rules::fail(
                source, diagnostic_rules::deferred_loan, span,
                "bind the owning receiver/temporary before deferring a loan into it",
                "defer-call",
                "The loan must last until the deferred call. Declare the owner before "
                "the defer and borrow from it.",
                {},
                {{"loan", loans.at(static_cast<size_t>(reference.loan)).span,
                  "the deferred call would borrow this temporary"}});
        }
        if (temporary_roots.contains(path.root)) {
            diagnostic_rules::fail(source, diagnostic_rules::borrow_deferred_temporary, span,
                                   "a deferred reference cannot borrow a temporary receiver",
                                   "defer-call",
                                   "Bind the receiver before deferring the call and keep it "
                                   "alive until the block exits.",
                                   {},
                                   {{"loan", loans.at(static_cast<size_t>(reference.loan)).span,
                                     "the borrowed value originates here"}});
        }
    }
}

void BorrowChecker::store_value(State& state, int id, Type type, Value value, int level) {
    SiteScope site_scope(Site::version);
    value.moves.clear();
    // Mutable callees can change scalar optional storage. Do not retain stale tag facts.
    if (!type.contains_borrow() && !generic_results.tracks(type)) {
        value = unknown(type);
    }
    auto pending = value.results;
    if (!value.references.empty()) {
        state.add_borrower(id);
        state.touch(id);
        note_holder(value.references, id, NoteSite::store);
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

} // namespace crux::borrow_internal
