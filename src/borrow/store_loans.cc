#include "borrow/engine.h"

#include <algorithm>
#include <cstddef>
#include <optional>
#include <utility>
#include <vector>

#include "borrow/flow_state.h"
#include "borrow/loan_set.h"
#include "borrow/options.h"
#include "borrow/places.h"
#include "borrow_place.hpp"
#include "diagnostic_rules.hpp"
#include "model/ast.h"
#include "model/declarations.h"
#include "model/type.h"
#include "source/source_file.h"
#include "source/span.h"

namespace crux::borrow_internal {

std::optional<std::vector<Reference>> BorrowChecker::recorded_carried(const Root& root,
                                                       const Projection& fields) const {
    for (const auto& [key, references] : deref_carried) {
        if (key.root != root || !within(fields, key.fields)) {
            continue;
        }
        const Projection below(fields.begin() + static_cast<std::ptrdiff_t>(key.fields.size()),
                               fields.end());
        std::vector<Reference> result;
        for (const auto& reference : references) {
            if (within(reference.at, below)) {
                auto inner = reference;
                inner.at.erase(inner.at.begin(),
                               inner.at.begin() + static_cast<std::ptrdiff_t>(below.size()));
                result.push_back(std::move(inner));
            }
        }
        return result;
    }
    return std::nullopt;
}

std::optional<std::vector<Reference>> BorrowChecker::carried_references(const State& state, const Path& path,
                                                         const Projection& extra,
                                                         const Type& type) const {
    Projection fields = path.fields;
    fields.insert(fields.end(), extra.begin(), extra.end());
    const auto special = [](size_t field) {
        return field == carried_loans || field == owner_deref || returned_origin(field);
    };
    std::vector<Reference> result;
    if (auto recorded = recorded_carried(path.root, fields)) {
        return recorded;
    }
    if (!fields.empty() && fields[0] == carried_loans && path.root.is_parameter() &&
        std::none_of(fields.begin() + 1, fields.end(), special)) {
        // DF.3b slice 5 (D767): inside a `&R` parameter's referent, below a reference
        // field (`(*$env).f` of `f: &F`): that field's referent's loans (second level).
        const auto found = carried_nested.find(path.root.symbol());
        if (found == carried_nested.end()) {
            return std::nullopt;
        }
        const Projection rest(fields.begin() + 1, fields.end());
        bool matched = false;
        for (const auto& [first, reference] : found->second) {
            if (!within(rest, first)) {
                continue;
            }
            matched = true;
            const Projection below(rest.begin() + static_cast<std::ptrdiff_t>(first.size()),
                                   rest.end());
            if (within(reference.at, below)) {
                auto inner = reference;
                inner.at.erase(inner.at.begin(),
                               inner.at.begin() + static_cast<std::ptrdiff_t>(below.size()));
                result.push_back(std::move(inner));
            }
        }
        if (!matched) {
            return std::nullopt;
        }
        return result;
    }
    if (std::any_of(fields.begin(), fields.end(), special)) {
        return std::nullopt;
    }
    if (std::any_of(fields.begin(), fields.end(), fresh_field)) {
        return std::nullopt; // D1031: no recorded dereference reached it
    }
    if (const auto* local = local_find(state, path)) {
        for (const auto& reference : projection(local->value, fields, type).references.def()) {
            result.push_back(reference);
        }
        return result;
    }
    if (!path.root.is_parameter()) {
        return std::nullopt;
    }
    const auto found = carried_parameters.find(path.root.symbol());
    if (found == carried_parameters.end()) {
        return std::nullopt;
    }
    for (auto reference : found->second) {
        if (within(reference.at, fields)) {
            reference.at.erase(reference.at.begin(),
                               reference.at.begin() +
                                   static_cast<std::ptrdiff_t>(fields.size()));
            result.push_back(std::move(reference));
        }
    }
    return result;
}

void BorrowChecker::same_loan_store(const Expr& place, const std::vector<Access>& targets, const Value& value,
                     const State& state, Span span) const {
    if (!region_checks || !place.type.contains_borrow()) {
        return;
    }
    // The field path below the innermost reference to borrow-carrying storage.
    Projection extra;
    bool through = false;
    bool indexed = false;
    for (const Expr* at = &place;
         at->kind == Expr::Member || at->kind == Expr::Index || at->kind == Expr::Dereference;
         at = at->args[0].get()) {
        if (at->kind == Expr::Member) {
            extra.insert(extra.begin(), at->field_indices[0]);
        } else if (at->kind == Expr::Index) {
            indexed = true;
        }
        const auto& base = at->args[0]->type;
        if (base.reference() && base.element->contains_borrow()) {
            through = true;
            break;
        }
    }
    if (!through) {
        return;
    }
    constexpr const char* rule =
        "a borrow stored through a reference may carry only the loans that field already "
        "holds (same-loan store: `self.v = self.v.slice(i, j)`; move an exclusive view out "
        "first)";
    if (indexed) {
        diagnostic_rules::fail(source, diagnostic_rules::borrow_indexed_store, span, rule,
                               "store-through-reference",
                               "Update the owning collection directly instead of retaining a "
                               "new borrow through an index.");
    }
    const LoanSet stored = value.references.check();
    for (const auto& target : targets) {
        // The reference the place was reached through: the permit whose loan path the
        // target extends by exactly `extra`.
        if (target.path.fields.size() < extra.size()) {
            diagnostic_rules::fail(
                source, diagnostic_rules::borrow_same_loan_store, span, rule,
                "store-through-reference",
                "Keep the original borrow in this field or update the owner directly.");
        }
        const Projection base(target.path.fields.begin(),
                              target.path.fields.end() -
                                  static_cast<std::ptrdiff_t>(extra.size()));
        std::optional<std::vector<Reference>> carried;
        std::optional<Span> destination_loan;
        for (const int id : target.permits) {
            const auto& loan = loans.at(static_cast<size_t>(id));
            if (loan.path.root != target.path.root || loan.path.fields != base) {
                continue;
            }
            destination_loan = loan.span;
            if (auto found = borrowed_carried.find(id); found != borrowed_carried.end()) {
                carried.emplace();
                for (auto inner : found->second) {
                    if (within(inner.at, extra)) {
                        inner.at.erase(inner.at.begin(),
                                       inner.at.begin() +
                                           static_cast<std::ptrdiff_t>(extra.size()));
                        carried->push_back(std::move(inner));
                    }
                }
            } else if (loan.path.root.is_parameter()) {
                carried = carried_references(state, loan.path, extra, place.type);
            }
            break;
        }
        // R4-5 (D1025): a container store's own by-value sources may go anywhere in `*self`.
        const auto parameter = direct_parameter(target.path);
        const auto relaxed = [&](const Reference& reference) {
            return parameter && relaxed_store(*parameter, reference.loan);
        };
        if (!carried && std::all_of(stored.begin(), stored.end(), relaxed)) {
            continue;
        }
        if (!carried) {
            if (destination_loan) {
                diagnostic_rules::fail(
                    source, diagnostic_rules::borrow_same_loan_store, span, rule,
                    "store-through-reference",
                    "Keep the original borrow in this field or update the owner directly.", {},
                    {{"loan", *destination_loan, "the destination is borrowed here"}});
            }
            diagnostic_rules::fail(
                source, diagnostic_rules::borrow_same_loan_store, span, rule,
                "store-through-reference",
                "Keep the original borrow in this field or update the owner directly.");
        }
        for (const auto& reference : stored) {
            const bool held =
                relaxed(reference) ||
                std::any_of(carried->begin(), carried->end(), [&](const Reference& inner) {
                    return inner.at == reference.at &&
                           (inner.loan == reference.loan ||
                            returned_below(reference.loan, inner.loan));
                });
            if (!held) {
                diagnostic_rules::fail(
                    source, diagnostic_rules::borrow_same_loan_store, span, rule,
                    "store-through-reference",
                    "Keep the original borrow in this field or update the owner directly.", {},
                    {{"loan", loans.at(static_cast<size_t>(reference.loan)).span,
                      "the borrowed value originates here"}});
            }
        }
    }
}

void BorrowChecker::same_loan_call_store(const Expr& e, const Reference& target, const Type& referent,
                          const LoanSet& stored, Span span, const State& state) const {
    if (!region_checks || stored.empty()) {
        return;
    }
    constexpr const char* rule =
        "a call that may store into `*dest` (a `&mut T` parameter) may store only the loans "
        "`*dest` already holds (same-loan store); pass a local's `&mut` (or assign it "
        "directly) to give it new loans";
    const auto& loan = loans.at(static_cast<size_t>(target.loan));
    std::optional<std::vector<Reference>> carried;
    if (auto found = borrowed_carried.find(target.loan); found != borrowed_carried.end()) {
        carried = found->second;
    } else if (loan.path.root.is_parameter()) {
        carried = carried_references(state, loan.path, {}, referent);
    }
    if (!carried) {
        diagnostic_rules::fail(source, diagnostic_rules::borrow_same_loan_call, e.span, rule,
                               "pass-destination",
                               "Pass a mutable reference to a whole local when the call needs "
                               "to store a new borrow.",
                               {}, {{"loan", loan.span, "the destination is borrowed here"}});
    }
    for (const auto& reference : stored) {
        const bool held =
            std::any_of(carried->begin(), carried->end(), [&](const Reference& inner) {
                return inner.at == reference.at && (inner.loan == reference.loan ||
                                                    returned_below(reference.loan, inner.loan));
            });
        if (!held) {
            diagnostic_rules::fail(source, diagnostic_rules::borrow_same_loan_call, span, rule,
                                   "pass-destination",
                                   "Pass a mutable reference to a whole local when the call "
                                   "needs to store a new borrow.",
                                   {},
                                   {{"loan", loans.at(static_cast<size_t>(reference.loan)).span,
                                     "the borrowed value originates here"}});
        }
    }
}

void BorrowChecker::store_into_local(const Path& path, const LoanSet& stored, State& state) {
    auto* local = local_at(state, path);
    for (auto reference : stored) {
        reference.at.insert(reference.at.begin(), path.fields.begin(), path.fields.end());
        local->value.references.add(reference);
    }
    std::erase_if(local->value.tags,
                  [&](const auto& fact) { return within(fact.first, path.fields); });
    refresh_presence(local->value, local->type);
    if (!local->value.references.empty()) {
        state.add_borrower(path.root.symbol());
        state.touch(path.root.symbol());
        note_holder(local->value.references, path.root.symbol(), NoteSite::field);
    }
}

LoanSet BorrowChecker::store_source_loans(const Expr& arg, StoreInto::Kind kind, const Value& argument,
                           const State& state) const {
    if (kind != StoreInto::Referent) {
        return argument.references.check();
    }
    LoanSet result;
    for (const auto& reference : argument.references.def()) {
        const auto& loan = loans.at(static_cast<size_t>(reference.loan));
        std::optional<std::vector<Reference>> carried;
        if (loan.shared_record) {
            carried = shared_fields(reference, *arg.type.element);
        } else if (auto found = borrowed_carried.find(reference.loan);
                   found != borrowed_carried.end()) {
            carried = found->second;
        } else if (loan.path.root.is_parameter()) {
            carried = carried_references(state, loan.path, {}, *arg.type.element);
        }
        if (!carried) {
            lost_carried(arg.span,
                         "the loans this argument's referent carries could not be identified",
                         "pass-argument", loan.span);
        }
        for (const auto& inner : *carried) {
            result.insert(inner);
        }
    }
    return result;
}

std::optional<size_t> BorrowChecker::direct_parameter(const Path& path) const {
    if (!path.root.is_parameter()) {
        return std::nullopt;
    }
    for (const size_t field : path.fields) {
        if (field == carried_loans || field == owner_deref || returned_origin(field) ||
            detached_field(field)) {
            return std::nullopt;
        }
    }
    const auto found = parameter_roots.find(path.root);
    if (found == parameter_roots.end()) {
        return std::nullopt;
    }
    return found->second;
}

bool BorrowChecker::relaxed_store(size_t dest, int loan) const {
    if (!function.store_into) {
        return false;
    }
    for (const auto& entry : *function.store_into) {
        if (!entry.whole || entry.dest != dest) {
            continue;
        }
        for (const auto& from : entry.sources) {
            if (from.kind != StoreInto::Value) {
                continue;
            }
            for (const auto& [id, index] : value_loan_parameter) {
                if (index == from.index && id == loan) {
                    return true;
                }
            }
        }
    }
    return false;
}

void BorrowChecker::whole_store_call(const Expr& e, const StoreInto& entry, const Type& referent,
                      const LoanSet& loans_in, const LoanSet& targets, State& state) {
    const Span span = e.args[entry.sources[0].index]->span;
    LoanSet placed;
    if (entry.opaque) {
        for (auto reference : loans_in) {
            reference.at.clear();
            placed.insert(reference);
        }
    } else {
        std::vector<std::pair<Projection, Type::Form>> leaves;
        borrow_paths(referent, {}, leaves);
        for (const auto& [at, kind] : leaves) {
            for (auto reference : loans_in) {
                reference.at = at;
                placed.insert(reference);
            }
        }
    }
    for (const auto& target : targets) {
        const auto& loan = loans.at(static_cast<size_t>(target.loan));
        if (loan.path.root.is_local() && loan.path.fields.empty() &&
            borrowed_carried.contains(target.loan) && local_find(state, loan.path)) {
            const Path path = loan.path;
            store_into_local(path, placed, state);
            continue;
        }
        if (!region_checks) {
            continue;
        }
        const auto parameter = direct_parameter(loan.path);
        LoanSet rest;
        for (const auto& reference : loans_in) {
            if (!parameter || !relaxed_store(*parameter, reference.loan)) {
                rest.insert(reference);
            }
        }
        if (rest.empty()) {
            continue;
        }
        if (parameter && !entry.opaque) {
            same_loan_call_store(e, target, referent, rest, span, state);
            continue;
        }
        if (parameter) {
            const auto carried = carried_references(state, loan.path, {}, referent);
            const bool held =
                carried && std::all_of(rest.begin(), rest.end(), [&](const Reference& r) {
                    return std::any_of(
                        carried->begin(), carried->end(), [&](const Reference& inner) {
                            return inner.loan == r.loan || returned_below(r.loan, inner.loan);
                        });
                });
            if (held) {
                continue;
            }
        }
        diagnostic_rules::fail(
            source, diagnostic_rules::borrow_indirect_store, span,
            entry.opaque ? "`ArenaList.push` of a borrowed value needs the list itself as a "
                           "local (`list.push(v)` on a `var list`), or `self` of a function "
                           "whose signature may store a by-value `<ref T>` parameter into it "
                           "(`fn G.pass<ref F>(self: &mut G, f: F)`); a list behind another "
                           "reference or inside another value cannot take new loans"
                         : "this call may store a borrowed value anywhere into a `&mut` "
                           "argument; pass a whole local's `&mut`, or `self` of a function "
                           "whose signature may store the same by-value `<ref T>` parameter",
            "pass-destination", "Pass a whole local as the destination of the store.");
    }
}

LoanSet BorrowChecker::store_call(const Expr& e, const std::vector<LoanSet>& stored,
                   const std::vector<LoanSet>& dests, State& state) {
    LoanSet result_stored;
    for (const auto& entry : *e.store_into) {
        const Type& referent = *e.args[entry.dest]->type.element;
        if (!referent.contains_borrow()) {
            continue;
        }
        LoanSet loans_in;
        for (const auto& source_entry : entry.sources) {
            const auto& from = stored[source_entry.index];
            if (source_entry.kind == StoreInto::Other && !from.empty() && region_checks) {
                diagnostic_rules::fail(
                    source, diagnostic_rules::borrow_store_argument,
                    e.args[source_entry.index]->span,
                    "this call may store a borrow from an argument whose type only "
                    "mentions `T` into a `&mut` parameter; only `T`, `&T` and `&mut "
                    "T` arguments are tracked (pass the value itself)",
                    "pass-argument",
                    "Pass the borrowed value directly so the call can track its loans.", {});
            }
            loans_in.merge(from);
        }
        if (loans_in.empty()) {
            continue;
        }
        if (entry.whole) {
            whole_store_call(e, entry, referent, loans_in, dests[entry.dest], state);
            continue;
        }
        if (e.store_result && e.borrow_source && entry.exact &&
            entry.dest == *e.borrow_source) {
            result_stored.merge(loans_in);
        }
        for (const auto& target : dests[entry.dest]) {
            const auto& loan = loans.at(static_cast<size_t>(target.loan));
            if (loan.path.root.is_local() && borrowed_carried.contains(target.loan) &&
                local_find(state, loan.path)) {
                const Path path = loan.path;
                store_into_local(path, loans_in, state);
            } else {
                same_loan_call_store(e, target, referent, loans_in,
                                     e.args[entry.sources[0].index]->span, state);
            }
        }
    }
    return result_stored;
}

} // namespace crux::borrow_internal
