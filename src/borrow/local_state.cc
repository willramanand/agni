#include "borrow/engine.h"

#include <algorithm>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

#include "borrow/flow_state.h"
#include "borrow/loan_set.h"
#include "borrow/options.h"
#include "borrow/places.h"
#include "borrow/receiver_views.h"
#include "borrow/work.h"
#include "diagnostic_rules.hpp"
#include "diagnostics/diagnostic.h"
#include "language/lang_items.h"
#include "model/ast.h"
#include "model/declarations.h"
#include "model/program.h"
#include "model/type.h"
#include "source/source_file.h"
#include "source/span.h"
#include "syntax/identifier.h"

namespace crux::borrow_internal {

bool BorrowChecker::match_arm_possible(const Expr& e, const MatchArm& arm, const Value& value,
                        bool has_struct_pattern) const {
    if (arm.is_struct_pattern || has_struct_pattern) {
        return true;
    }
    auto tags = tags_at(value, {});
    if (!tags) {
        return true;
    }
    if (!arm.wildcard) {
        return tags->contains(arm.variant_index);
    }
    // Linear in arms + tags (enums have no variant cap, so no arms x tags scan).
    std::unordered_set<size_t> named;
    for (const auto& candidate : e.arms) {
        if (!candidate->wildcard && !candidate->guard && candidate->field_tests.empty()) {
            named.insert(candidate->variant_index);
        }
    }
    return std::any_of(tags->begin(), tags->end(),
                       [&](size_t variant) { return !named.contains(variant); });
}

void BorrowChecker::discharge(const Value& scrutinee, State& state, Span span) {
    const LoanSet scrutinee_refs = scrutinee.references.def();
    for (const auto& reference : scrutinee_refs) {
        const auto& path = loans.at(static_cast<size_t>(reference.loan)).path;
        if (!local_find(state, path)) {
            continue; // a reference parameter's referent: the caller keeps its obligation
        }
        if (scrutinee_refs.size() != 1 || obligation_prefix(path.fields) != path.fields) {
            lost_result(span, "match-result");
        }
        auto& pending = local_at(state, path)->pending_results;
        expand_toward(pending, path.fields, true);
        pending.erase_if([&](const Projection& at) { return at == path.fields; });
    }
}

std::optional<Path> BorrowChecker::borrowed_referent(const Expr& e, const Value& scrutinee,
                                      const State& state) const {
    if (!e.args[0]->type.reference() || scrutinee.references.def().size() != 1) {
        return {};
    }
    const auto& path =
        loans.at(static_cast<size_t>(scrutinee.references.def().begin()->loan)).path;
    const auto* local = local_find(state, path);
    if (!local || local->pending_results.empty() ||
        obligation_prefix(path.fields) != path.fields) {
        return {};
    }
    return path;
}

void BorrowChecker::narrow(const Expr& e, const MatchArm& arm, const Path& path, State& state) const {
    if (arm.is_struct_pattern || std::any_of(e.arms.begin(), e.arms.end(), [](const auto& a) {
            return a->is_struct_pattern;
        })) {
        return;
    }
    std::unordered_set<size_t> named; // the catch-all holds none of these
    for (const auto& candidate : e.arms) {
        if (arm.wildcard && !candidate->wildcard && !candidate->guard &&
            candidate->field_tests.empty()) {
            named.insert(candidate->variant_index);
        }
    }
    const size_t depth = path.fields.size();
    auto& pending = local_at(state, path)->pending_results;
    expand_toward(pending, path.fields, true);
    pending.erase_if([&](const Projection& at) {
        if (at.size() <= depth || !within(at, path.fields)) {
            return false;
        }
        return arm.wildcard ? named.contains(at[depth]) : at[depth] != arm.variant_index;
    });
}

bool BorrowChecker::fresh_task(const Type& type, const Expr& init) const {
    if (!receiver_views || receiver_views->task_effect(init) != TaskEffect::Create ||
        !generic_results.may_store_result(type) || type.contains_linear() ||
        !program.is_lang_item(LangItem::Task, type)) {
        return false;
    }
    for (const auto& field : program.structures->at(type.name)->fields) {
        if (generic_results.may_store_result(field.type) &&
            (field.name != "output" || field.type.form != Type::Optional)) {
            return false;
        }
    }
    return true;
}

void BorrowChecker::reinstate(const Path& path, const Type& referent, State& state) {
    // CX-688 anchors a raw reborrow to its pointer for loan conflicts.
    // Its pointee is separate storage. A callee can change that storage
    // without putting a result in the pointer or its enclosing local.
    if (!local_find(state, path) || std::ranges::any_of(path.fields, pointee_field)) {
        return;
    }
    auto* local = local_at(state, path);
    local->task_executor = Local::unknown_executor;
    auto prefix = obligation_prefix(path.fields);
    const Type* type = &referent;
    if (prefix.size() != path.fields.size()) {
        // Result summaries use type addresses as identities. A flow-state local
        // can be copied or retired at a loop join. Keep one type per binding for
        // the whole body, including when the projection widens to its root.
        const auto& root_type =
            widened_types.try_emplace(path.root.symbol(), local->type).first->second;
        type = type_at(root_type, prefix, 0);
        if (!type) {
            prefix.clear();
            type = &root_type;
        }
    }
    auto fresh = unknown(*type);
    embed(local->value, prefix, fresh);
    refresh_presence(local->value, local->type);
    note_holder(local->value.references, path.root.symbol(),
                NoteSite::reinstate); // a narrower region
    replace_results(local->pending_results, prefix, fresh.results);
    if (!local->pending_results.empty()) {
        state.add_pending(path.root.symbol());
    }
}

std::optional<size_t> BorrowChecker::whole_parameter(const Path& path, const Type& type) const {
    auto found = parameter_roots.find(path.root);
    if (found != parameter_roots.end() &&
        (path.fields.empty() || returned_origin(path.fields.front()))) {
        const Type* input = &function.parameters[found->second].type;
        while (input->form == Type::Optional) {
            input = input->element.get();
        }
        if (input->reference()) {
            return *input->element == type ? std::optional<size_t>{found->second}
                                           : std::optional<size_t>{};
        }
        std::vector<std::pair<Projection, Type::Form>> paths;
        borrow_paths(*input, {}, paths);
        for (const auto& [at, kind] : paths) {
            // A `ref T` path (DF.3a) has no referent type: it never names `type`.
            const auto& carried = reference_type(*input, at);
            if (kind == Type::MutableReference && carried.element && *carried.element == type) {
                return found->second;
            }
        }
    }
    return {};
}

[[noreturn]] void BorrowChecker::path_move(Span span, Span moved, const std::string& message, bool field,
                            bool overwrite) const {
    auto diagnostic = diagnostic_rules::error(
        source, field ? diagnostic_rules::path_field_move : diagnostic_rules::path_move, span,
        message, overwrite ? "write-field" : "use",
        overwrite ? "Reinitialize the whole moved field before writing one of its parts."
                  : "The value must be available on every incoming path. Return from the "
                    "branch that moves it or move it once after the branches join.");
    if (span.start < span.end && span.end <= source.text.size()) {
        const auto place =
            std::string_view(source.text).substr(span.start, span.end - span.start);
        auto part = place;
        while (valid_identifier(part.substr(0, part.find('.')))) {
            const auto dot = part.find('.');
            if (dot == std::string_view::npos) {
                diagnostic.facts->place = place;
                break;
            }
            part.remove_prefix(dot + 1);
        }
    }
    if (moved.end > 0) {
        const auto& [at, note] = diagnostic.related.emplace_back(
            source.locate(moved), field ? "field moved here" : "moved here");
        diagnostic.facts->origin.push_back({"move", at, note});
    }
    source.fail(std::move(diagnostic));
}

[[noreturn]] void BorrowChecker::fail_local_moved(const Local& local, const std::string& message,
                                   Span span) const {
    if (local.status != Local::Moved) {
        path_move(span, local.move_site.span, message, false);
    }
    Diagnostic diagnostic{"E0201", message, span, source.locate(span)};
    if (local.move_site.span.end > 0) {
        diagnostic.related.push_back(
            {source.locate(local.move_site.span), local.move_site.inferred_capture
                                                      ? "moved here (inferred move capture)"
                                                      : "moved here"});
    }
    source.fail(std::move(diagnostic));
}

void BorrowChecker::require_ready(const Local& local, Span span) {
    if (local.status != Local::Ready) {
        fail_local_moved(local, "noncopyable value was moved on an incoming control-flow path",
                         span);
    }
    const Type* type = &local.type;
    while (type->form == Type::Optional) {
        type = type->element.get();
    }
    if (type->reference() && local.value.terminal && local.value.references.empty()) {
        diagnostic_rules::fail(source, diagnostic_rules::reference_liveness, span,
                               "reference liveness could not be established", "use-reference",
                               "Borrow the source again at the point of use.",
                               diagnostic_place(nullptr, span),
                               {{"expression", span, "this use has no known live loan"}});
    }
}

void BorrowChecker::retain(State& state, const Value& value) {
    SiteScope site_scope(Site::version);
    if (engine == Engine::sparse) {
        if (value.references.empty()) {
            return;
        }
        charge(1);
        Value kept;
        kept.references = value.references;
        kept.absences = value.absences;
        kept.tags = value.tags;
        kept.terminal = value.terminal;
        note_holder(kept.references, RefRegions::kHeld, NoteSite::retain);
        state.hold({Reference{}, true, std::move(kept)});
        return;
    }
    const LoanSet value_refs = value.references.def();
    charge(value_refs.size());
    for (const auto& reference : value_refs) {
        state.hold({reference, certain_reference(value, reference)});
    }
}

} // namespace crux::borrow_internal
