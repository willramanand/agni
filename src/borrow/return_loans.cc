#include "borrow/engine.h"

#include <algorithm>
#include <cstddef>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "borrow/flow_state.h"
#include "borrow/loan_set.h"
#include "borrow/places.h"
#include "borrow_place.hpp"
#include "diagnostic_rules.hpp"
#include "model/ast.h"
#include "model/declarations.h"
#include "model/program.h"
#include "model/type.h"
#include "source/source_file.h"
#include "source/span.h"
#include "syntax/identifier.h"

namespace crux::borrow_internal {

bool BorrowChecker::returned_below(int loan, int held) const {
    const auto& base = loans.at(static_cast<size_t>(held)).path;
    for (size_t step = 0; step < loans.size(); ++step) {
        const auto found = returned_input_of.find(loan);
        if (found == returned_input_of.end() || found->second < 0) {
            return false;
        }
        const auto& path = loans.at(static_cast<size_t>(loan)).path;
        const auto& prev_loan = loans.at(static_cast<size_t>(found->second));
        const size_t origin_idx = prev_loan.path.fields.size() + (prev_loan.anchor ? 1 : 0);
        if (path.root != base.root || path.fields.size() <= base.fields.size() ||
            path.fields.size() <= origin_idx || !prefix_of(base.fields, path.fields) ||
            !returned_origin(path.fields[origin_idx])) {
            return false;
        }
        loan = found->second;
        if (loan == held) {
            return true;
        }
    }
    return false;
}

LoanSet BorrowChecker::field_references(const Expr& e, const Value& source_value, const State& state,
                         bool& field_complete) const {
    const Type* type = &e.args[*e.borrow_source]->type;
    const bool through = type->reference();
    if (through) {
        type = type->element.get();
    }
    for (const size_t field : e.borrow_field) {
        type = &program.structures->at(type->name)->fields[field].type;
    }
    const auto input = source_value.references.def();
    LoanSet result;
    for (const auto& reference : input) {
        if (!through) {
            if (within(reference.at, e.borrow_field)) {
                result.insert(reference);
            }
            continue;
        }
        const auto& loan = loans.at(static_cast<size_t>(reference.loan));
        if (loan.shared_record) {
            // The selected field also depends on every returned source.
            result.insert(reference);
            continue;
        }
        std::optional<std::vector<Reference>> carried;
        if (auto found = borrowed_carried.find(reference.loan);
            found != borrowed_carried.end()) {
            carried.emplace();
            for (auto inner : found->second) {
                if (within(inner.at, e.borrow_field)) {
                    inner.at.erase(inner.at.begin(),
                                   inner.at.begin() +
                                       static_cast<std::ptrdiff_t>(e.borrow_field.size()));
                    carried->push_back(std::move(inner));
                }
            }
        } else if (loan.path.root.is_parameter()) {
            carried = carried_references(state, loan.path, e.borrow_field, *type);
        }
        if (!carried) {
            lost_carried(e.span,
                         "the loans this ref struct field carries could not be identified",
                         "read-field", loan.span);
        }
        for (const auto& inner : *carried) {
            result.insert(inner);
        }
    }
    // A mutable sibling says nothing about the selected field. Rely on
    // the projection alone only when every possible tag has all its loans.
    // Missing loans and unknown referents keep the full input guard.
    if (!input.empty() && !e.borrow_field.empty() &&
        (result.empty() || e.type.contains_mutable_borrow())) {
        const auto complete = [&](const Value& value, Projection fields) {
            fields.insert(fields.end(), e.borrow_field.begin(), e.borrow_field.end());
            auto selected = projection(value, fields, *type);
            unsigned missing = 0;
            return (result.empty() == selected.references.empty()) &&
                   available(*type, selected, {}, &missing) && !missing;
        };
        if (!through) {
            field_complete = complete(source_value, {});
        } else {
            field_complete =
                std::all_of(input.begin(), input.end(), [&](const auto& reference) {
                    const auto& path = loans.at(static_cast<size_t>(reference.loan)).path;
                    const auto* local = local_find(state, path);
                    return local && complete(local->value, path.fields);
                });
        }
    }
    return result;
}

Value BorrowChecker::projection(const Value& value, const Projection& prefix, const Type& type) const {
    auto result = unknown(type);
    result.results = project_results(value.results, prefix);
    result.moves = value.moves;
    for (auto reference : value.references.def()) {
        if (within(reference.at, prefix)) {
            reference.at.erase(reference.at.begin(),
                               reference.at.begin() +
                                   static_cast<std::ptrdiff_t>(prefix.size()));
            result.references.add(reference);
        }
    }
    for (const auto& [path, tags] : value.tags) {
        if (within(path, prefix)) {
            set_tags(result,
                     Projection(path.begin() + static_cast<std::ptrdiff_t>(prefix.size()),
                                path.end()),
                     tags);
        }
    }
    refresh_presence(result, type);
    return result;
}

void BorrowChecker::borrow_paths(const Type& type, Projection prefix,
                  std::vector<std::pair<Projection, Type::Form>>& paths) const {
    if (!type.contains_borrow()) {
        return;
    }
    if (type.reference()) {
        paths.emplace_back(std::move(prefix), type.form);
    } else if (type.form == Type::Array) {
        // PF1.b (D1036): the array level is transparent: every element's loans sit at the
        // element's own positions (the container region = the join of its elements').
        borrow_paths(*type.element, std::move(prefix), paths);
    } else if (type.borrow_parameter()) {
        // DF.3a (D122): a `ref T` value's loans are opaque: one loan at its own path,
        // exclusive unless `T: Copy` (only shared borrows copy).
        paths.emplace_back(std::move(prefix), type.traits->mutable_borrows
                                                  ? Type::MutableReference
                                                  : Type::SharedReference);
    } else if (type.form == Type::Optional) {
        prefix.push_back(optional_payload);
        borrow_paths(*type.element, std::move(prefix), paths);
    } else if (type.form == Type::Result) {
        auto success = prefix;
        success.insert(success.end(), {0, 0});
        borrow_paths(*type.element, std::move(success), paths);
        prefix.insert(prefix.end(), {1, 0});
        borrow_paths(*type.error, std::move(prefix), paths);
    } else if (type.ref_struct() && type.traits->enumeration) {
        // R4-13 (D948): a ref enum carries each payload field's loans at {variant, field}.
        const auto& variants = program.enumerations->at(type.name)->variants;
        for (size_t v = 0; v < variants.size(); ++v) {
            for (size_t f = 0; f < variants[v].fields.size(); ++f) {
                auto field = prefix;
                field.insert(field.end(), {v, f});
                borrow_paths(variants[v].fields[f].type, std::move(field), paths);
            }
        }
    } else if (type.ref_struct()) {
        // R4b b6: a ref struct carries each borrowed field's loans at that field's path.
        const auto& fields = program.structures->at(type.name)->fields;
        for (size_t f = 0; f < fields.size(); ++f) {
            auto field = prefix;
            field.push_back(f);
            borrow_paths(fields[f].type, std::move(field), paths);
        }
    } else {
        throw std::logic_error(
            "internal error: unsupported borrowed aggregate reached analysis");
    }
}

const Type& BorrowChecker::reference_type(const Type& type, const Projection& path) const {
    const Type* current = &type;
    for (size_t i = 0; i < path.size();) {
        if (current->form == Type::Array) {
            current = current->element.get(); // PF1.b (D1036): no position of its own
            continue;
        }
        if (current->reference() && path[i] == carried_loans) {
            // D1031: a loan the referent carries; at most the pointer's own capability
            // reaches it (conservative for an exclusive pointer).
            return *current;
        }
        if (current->form == Type::Optional && path[i] == optional_payload) {
            current = current->element.get();
            ++i;
        } else if (current->form == Type::Result && i + 1 < path.size() && path[i + 1] == 0) {
            current = path[i] == 0 ? current->element.get() : current->error.get();
            i += 2;
        } else if (current->ref_struct() && current->traits->enumeration &&
                   i + 1 < path.size()) {
            // R4-13: a ref enum payload field at {variant, field}.
            const auto& variants = program.enumerations->at(current->name)->variants;
            if (path[i] >= variants.size() || path[i + 1] >= variants[path[i]].fields.size()) {
                throw std::logic_error(
                    "internal error: invalid carried-reference type projection");
            }
            current = &variants[path[i]].fields[path[i + 1]].type;
            i += 2;
        } else if (current->ref_struct() && !current->borrow_parameter() &&
                   !current->traits->enumeration &&
                   path[i] < program.structures->at(current->name)->fields.size()) {
            current = &program.structures->at(current->name)->fields[path[i]].type;
            ++i;
        } else {
            throw std::logic_error("internal error: invalid carried-reference type projection");
        }
    }
    while (current->form == Type::Array) {
        current = current->element.get();
    }
    // DF.3a: a `ref T` value's opaque loan ends at the parameter type (no referent).
    if (!current->reference() && !current->borrow_parameter()) {
        throw std::logic_error(
            "internal error: carried-reference projection is not a reference");
    }
    return *current;
}

void BorrowChecker::embed(Value& into, const Projection& prefix, const Value& payload) const {
    replace_results(into.results, prefix, payload.results);
    for (auto reference : payload.references.def()) {
        reference.at.insert(reference.at.begin(), prefix.begin(), prefix.end());
        into.references.add(reference);
    }
    std::erase_if(into.tags, [&](const auto& fact) { return within(fact.first, prefix); });
    for (const auto& [path, tags] : payload.tags) {
        auto combined = prefix;
        combined.insert(combined.end(), path.begin(), path.end());
        set_tags(into, combined, tags);
    }
}

const Expr* BorrowChecker::borrow_source_local(const Expr& call, size_t index) {
    if (index >= call.args.size() || !call.args[index]) {
        return nullptr;
    }
    const Expr* root = call.args[index].get();
    bool borrowed = false; // `&x` of a local: a loan, whatever x's type
    while ((root->kind == Expr::Borrow || root->kind == Expr::Member ||
            root->kind == Expr::Present || root->kind == Expr::Index ||
            root->kind == Expr::Subslice || root->kind == Expr::Dereference ||
            root->kind == Expr::Move) &&
           !root->args.empty() && root->args[0]) {
        if (root->kind == Expr::Dereference && root->args[0]->type.pointer()) {
            return nullptr; // `&*p` of a raw pointer: no loan to lose
        }
        borrowed = borrowed || root->kind == Expr::Borrow || root->kind == Expr::Subslice;
        root = root->args[0].get();
    }
    if (root->kind != Expr::Name || !root->link_name.empty() || root->symbol < 0 ||
        !(borrowed || root->type.contains_borrow())) {
        return nullptr;
    }
    return root;
}

bool BorrowChecker::available(const Type& type, Value& value, Projection prefix,
               unsigned* missing) const {
    if (!type.contains_borrow()) {
        return true;
    }
    if (type.form == Type::Array) {
        // PF1.b: transparent
        return available(*type.element, value, std::move(prefix), missing);
    }
    if (type.reference() || type.borrow_parameter()) {
        // DF.3a: a `ref T` value's one opaque loan sits at its own path, like a reference.
        const LoanSet refs = value.references.def();
        const bool found =
            std::any_of(refs.begin(), refs.end(),
                        [&](const Reference& reference) { return reference.at == prefix; });
        if (!found && missing) {
            *missing |= type.form == Type::MutableReference ? missing_mut : missing_shared;
        }
        return found;
    }
    if (type.form == Type::Optional) {
        Facts<size_t> possible;
        if (may_tag(value, prefix, 0)) {
            possible.insert(0);
        }
        auto payload = prefix;
        payload.push_back(optional_payload);
        if (may_tag(value, prefix, 1) &&
            available(*type.element, value, std::move(payload), missing)) {
            possible.insert(1);
        }
        const bool exists = !possible.empty();
        set_tags(value, prefix, std::move(possible));
        return exists;
    }
    if (type.form == Type::Result) {
        Facts<size_t> possible;
        for (size_t variant = 0; variant < 2; ++variant) {
            auto payload = prefix;
            payload.insert(payload.end(), {variant, 0});
            if (may_tag(value, prefix, variant) &&
                available(variant == 0 ? *type.element : *type.error, value, std::move(payload),
                          missing)) {
                possible.insert(variant);
            }
        }
        const bool exists = !possible.empty();
        set_tags(value, prefix, std::move(possible));
        return exists;
    }
    if (type.ref_struct() && type.traits->enumeration) {
        // R4-13: a ref enum exists as each variant whose borrowed payload fields all can
        // (the variant facts narrow as for a Result).
        const auto& variants = program.enumerations->at(type.name)->variants;
        Facts<size_t> possible;
        for (size_t v = 0; v < variants.size(); ++v) {
            if (!may_tag(value, prefix, v)) {
                continue;
            }
            bool exists = true;
            for (size_t f = 0; f < variants[v].fields.size(); ++f) {
                auto field = prefix;
                field.insert(field.end(), {v, f});
                exists =
                    available(variants[v].fields[f].type, value, std::move(field), missing) &&
                    exists;
            }
            if (exists) {
                possible.insert(v);
            }
        }
        const bool exists = !possible.empty();
        set_tags(value, prefix, std::move(possible));
        return exists;
    }
    if (type.ref_struct()) {
        // R4b b6: a ref struct exists only when every borrowed field can.
        const auto& fields = program.structures->at(type.name)->fields;
        bool exists = true;
        for (size_t f = 0; f < fields.size(); ++f) {
            auto field = prefix;
            field.push_back(f);
            exists = available(fields[f].type, value, std::move(field), missing) && exists;
        }
        return exists;
    }
    throw std::logic_error("internal error: unsupported borrowed-value availability");
}

void BorrowChecker::filter_results(Value& value) const {
    for (const auto& [prefix, tags] : value.tags) {
        (void)tags;
        expand_toward(value.results, prefix, true);
    }
    Facts<Projection> kept;
    for (const auto& path : value.results) {
        bool active = true;
        for (const auto& [prefix, tags] : value.tags) {
            if (within(path, prefix) && path.size() > prefix.size()) {
                auto tag = path[prefix.size()] == optional_payload ? 1 : path[prefix.size()];
                if (!tags.contains(tag)) {
                    active = false;
                    break;
                }
            }
        }
        if (active) {
            kept.insert(path);
        }
    }
    value.results = std::move(kept);
}

void BorrowChecker::verify_return(const Value& value, Span span) {
    // R5.6a (D838): a sealed fresh-loan body is audited std code; its result is a new
    // allocation, not a place of its input.
    // R4-5 slice 3c (D1034): so is `ArenaList.get` (an element of the list's arena block).
    if (!region_checks || function.fresh_loan || function.carried_view) {
        return;
    }
    if (!function.borrow_source) {
        // D776: a borrowed result with no borrowed input (`fn help(): StringView`, the
        // checker's static_text_result) may only carry static-text loans.
        for (const auto& reference : value.references.check()) {
            if (!static_text_root(loans.at(static_cast<size_t>(reference.loan)).path.root)) {
                const bool certain = certain_reference(value, reference);
                diagnostic_rules::fail(
                    source,
                    certain ? diagnostic_rules::borrow_nonstatic_result
                            : diagnostic_rules::possible_return_source,
                    span,
                    "a returned borrow with no borrowed input may only hold static "
                    "text; add a borrowed input",
                    "return",
                    "Borrow from an input that outlives the call or return static text.", {},
                    {{"loan", loans.at(static_cast<size_t>(reference.loan)).span,
                      certain ? "the borrowed value originates here"
                              : "the returned value may borrow from here"},
                     {"contract", function.span, "this function has no borrowed input"}});
            }
        }
        return;
    }
    // sp6f2: sparse -> the escape summary's `foreign` flag decides; a hit replays the scan.
    // R4b b7: a `from p.field` source checks every loan's path (no summary fast path).
    const bool sparse = h_side() && function.borrow_field.empty();
    if (sparse && !escape_of(value.references).foreign) {
        return;
    }
    const auto& parameter = function.parameters[*function.borrow_source];
    const auto origin = Root::parameter(parameter.symbol);
    Projection field;
    std::string name = parameter.name;
    if (!function.borrow_field.empty()) {
        if (parameter.type.reference()) {
            field.push_back(carried_loans);
        }
        field.insert(field.end(), function.borrow_field.begin(), function.borrow_field.end());
        for (const auto& part : function.borrow_from_fields) {
            name += '.' + part;
        }
    }
    // R4-14 (D949): with `from a, b`, a loan rooted at any listed input is fine.
    if (function.borrow_sources_more) {
        for (const size_t i : *function.borrow_sources_more) {
            name += "', '";
            name += function.parameters[i].name;
        }
    }
    for (const auto& reference : value.references.check()) {
        const auto& loan = loans.at(static_cast<size_t>(reference.loan));
        const Root root = loan.path.root;
        if ((root != origin || !within(loan.path.fields, field)) && !static_text_root(root) &&
            !more_source_root(root)) {
            const bool receiver_default = function.receiver && *function.borrow_source == 0 &&
                                          function.borrow_from.empty();
            // A union of loans at a join loses correlations between branches.
            // A candidate outside the contract need not reach this return.
            const bool certain = certain_reference(value, reference);
            auto diagnostic = diagnostic_rules::error(
                source,
                !certain           ? diagnostic_rules::possible_return_source
                : receiver_default ? diagnostic_rules::borrow_return_receiver
                                   : diagnostic_rules::borrow_return_input,
                span, "returned reference must borrow from input '" + name + "'", "return",
                !certain ? "The compiler cannot rule out another source. Return the allowed "
                           "input directly on each branch."
                : receiver_default ? "A method result borrows from self by default. Return a "
                                     "view of self or declare the intended input with `from`."
                                   : "Return a view of an allowed input or review the result's "
                                     "source contract.");
            auto& facts = *diagnostic.facts;
            if (certain && root.is_parameter()) {
                for (const auto& input : function.parameters) {
                    if (input.symbol == root.symbol() && valid_identifier(input.name)) {
                        facts.place = input.name;
                        break;
                    }
                }
            }
            facts.origin.push_back({"loan", source.locate(loan.span),
                                    certain ? "the returned value borrows from here"
                                            : "the returned value may borrow from here"});
            facts.origin.push_back({"contract", source.locate(parameter.span),
                                    receiver_default
                                        ? "self is the default source of the returned borrow"
                                        : "the result may borrow from this input"});
            if (function.borrow_sources_more) {
                for (const auto index : *function.borrow_sources_more) {
                    facts.origin.push_back({"contract",
                                            source.locate(function.parameters[index].span),
                                            "the result may also borrow from this input"});
                }
            }
            source.fail(std::move(diagnostic));
        }
    }
    if (!function.borrow_field.empty() && parameter.type.reference()) {
        verify_split_return(value, parameter, name, span);
    }
    if (sparse) {
        throw std::logic_error("internal error: the replay of a return check raised nothing");
    }
}

void BorrowChecker::verify_split_return(const Value& value, const Parameter& parameter,
                         const std::string& name, Span span) const {
    const auto found = carried_parameters.find(parameter.symbol);
    if (found == carried_parameters.end()) {
        return;
    }
    std::vector<int> exclusive;
    for (const auto& carried : found->second) {
        if (within(carried.at, function.borrow_field) &&
            reference_type(*parameter.type.element, carried.at).form ==
                Type::MutableReference) {
            exclusive.push_back(carried.loan);
        }
    }
    for (const auto& reference : value.references.check()) {
        const auto& path = loans.at(static_cast<size_t>(reference.loan)).path;
        for (const int held : exclusive) {
            const auto& base = loans.at(static_cast<size_t>(held)).path;
            if (path.root != base.root || !within(path.fields, base.fields) ||
                reference.loan == held || returned_below(reference.loan, held)) {
                continue;
            }
            std::string message = "a result returned from '";
            message += name;
            message += "' reaches an exclusive loan the field still holds, so the next call "
                       "could return it again; move the view out and split it "
                       "(`(move self.rest).split_first_mut()`), restore the rest, and "
                       "return the split part";
            diagnostic_rules::fail(source, diagnostic_rules::borrow_split_result, span, message,
                                   "return",
                                   "Move the exclusive view out of the field, split it and "
                                   "restore the remainder before returning.",
                                   name,
                                   {{"loan", loans.at(static_cast<size_t>(reference.loan)).span,
                                     "the borrowed value originates here"},
                                    {"contract", parameter.span,
                                     "this parameter still holds the exclusive loan"}});
        }
    }
}

} // namespace crux::borrow_internal
