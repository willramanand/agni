#pragma once

#include "crux.hpp"

#include <initializer_list>

namespace crux::diagnostic_rules {
// Rules describe a failing check. The code alone cannot establish its certainty.
struct Rule {
    const char* code;
    const char* kind;
    const char* name;
};

inline constexpr Rule live_shared{"E0202", "proven", "borrow.exclusive-while-shared"};
inline constexpr Rule live_exclusive{"E0202", "proven", "borrow.access-while-exclusive"};
inline constexpr Rule possible_conflict{"E0202", "conservative", "borrow.possible-conflict"};
inline constexpr Rule shared_source{"E0202", "proven", "borrow.exclusive-from-shared"};
inline constexpr Rule path_move{"E0203", "conservative", "move.incoming-path"};
inline constexpr Rule path_field_move{"E0203", "conservative", "move.field-incoming-path"};
inline constexpr Rule consume_argument{"E0205", "proven", "move.consuming-argument"};
inline constexpr Rule unknown_type{"E0100", "proven", "resolution.unknown-type"};
inline constexpr Rule unknown_function{"E0100", "proven", "resolution.unknown-function"};
inline constexpr Rule unknown_binding{"E0100", "proven", "resolution.unknown-binding"};
inline constexpr Rule unknown_constant{"E0100", "proven", "resolution.unknown-constant"};
inline constexpr Rule type_mismatch{"E0102", "proven", "type.mismatch"};
inline constexpr Rule result_constructor{"E0102", "proven", "result.constructor"};
inline constexpr Rule borrow_transfer_capture{"E0204", "proven", "borrow.transfer-capture"};
inline constexpr Rule storage_owned_ref_struct{"E0207", "proven", "storage.owned-ref-struct"};
inline constexpr Rule storage_owned_borrow{"E0204", "proven", "storage.owned-borrow"};
inline constexpr Rule storage_boxed_capture{"E0207", "proven", "storage.boxed-capture"};
inline constexpr Rule borrow_missing_input{"E0204", "proven", "borrow.missing-input"};
inline constexpr Rule borrow_exclusive_input{"E0204", "proven", "borrow.exclusive-input"};
inline constexpr Rule storage_boxed_ref_struct{"E0207", "proven", "storage.boxed-ref-struct"};
inline constexpr Rule borrow_closure_result{"E0204", "proven", "borrow.closure-result"};
inline constexpr Rule storage_global_ref_struct{"E0207", "proven", "storage.global-ref-struct"};
inline constexpr Rule storage_global_borrow{"E0204", "proven", "storage.global-borrow"};
inline constexpr Rule storage_static_ref_struct{"E0207", "proven", "storage.static-ref-struct"};
inline constexpr Rule storage_static_borrow{"E0204", "proven", "storage.static-borrow"};
inline constexpr Rule storage_nested_ref_struct{"E0207", "proven", "storage.nested-ref-struct"};
inline constexpr Rule storage_borrowed_field{"E0204", "proven", "storage.borrowed-field"};
inline constexpr Rule storage_borrowed_layout{"E0207", "proven", "storage.borrowed-layout"};
inline constexpr Rule storage_self_reference{"E0207", "proven", "storage.self-reference"};
inline constexpr Rule storage_ref_struct_reference{"E0207", "proven",
                                                   "storage.ref-struct-reference"};
inline constexpr Rule storage_ref_payload{"E0207", "proven", "storage.ref-payload"};
inline constexpr Rule storage_borrowed_payload{"E0204", "proven", "storage.borrowed-payload"};
inline constexpr Rule borrow_source_without_borrow{"E0204", "proven",
                                                   "borrow.source-without-borrow"};
inline constexpr Rule borrow_invalid_input{"E0204", "proven", "borrow.invalid-input"};
inline constexpr Rule borrow_duplicate_input{"E0204", "proven", "borrow.duplicate-input"};
inline constexpr Rule borrow_invalid_field{"E0204", "proven", "borrow.invalid-field"};
inline constexpr Rule borrow_unborrowed_field{"E0204", "proven", "borrow.unborrowed-field"};
inline constexpr Rule borrow_escaping_closure{"E0204", "proven", "borrow.escaping-closure"};
inline constexpr Rule borrow_nested_closure{"E0204", "proven", "borrow.nested-closure"};
inline constexpr Rule borrow_associated_type{"E0204", "proven", "borrow.associated-type"};
inline constexpr Rule borrow_lending_implementation{"E0204", "proven",
                                                    "borrow.lending-implementation"};
inline constexpr Rule borrow_lending_requirement{"E0204", "proven", "borrow.lending-requirement"};
inline constexpr Rule borrow_mixed_source_path{"E0204", "proven", "borrow.mixed-source-path"};
inline constexpr Rule borrow_return_receiver{"E0204", "proven", "borrow.return-receiver"};
inline constexpr Rule borrow_indexed_store{"E0204", "proven", "borrow.indexed-store"};
inline constexpr Rule borrow_same_loan_store{"E0204", "proven", "borrow.same-loan-store"};
inline constexpr Rule borrow_same_loan_call{"E0204", "proven", "borrow.same-loan-call"};
inline constexpr Rule borrow_indirect_store{"E0204", "proven", "borrow.indirect-store"};
inline constexpr Rule borrow_store_argument{"E0204", "conservative", "borrow.store-argument"};
inline constexpr Rule borrow_nonstatic_result{"E0204", "proven", "borrow.nonstatic-result"};
inline constexpr Rule borrow_return_input{"E0204", "proven", "borrow.return-input"};
inline constexpr Rule possible_return_source{"E0204", "conservative",
                                             "borrow.possible-return-source"};
inline constexpr Rule borrow_split_result{"E0204", "proven", "borrow.split-result"};
inline constexpr Rule borrow_storage_escape{"E0204", "proven", "borrow.storage-escape"};
inline constexpr Rule borrow_temporary_receiver{"E0204", "proven", "borrow.temporary-receiver"};
inline constexpr Rule borrow_scope_escape{"E0204", "proven", "borrow.scope-escape"};
inline constexpr Rule borrow_scoped_input{"E0204", "proven", "borrow.scoped-input"};
inline constexpr Rule borrow_deferred_temporary{"E0204", "proven", "borrow.deferred-temporary"};
inline constexpr Rule borrow_arm_escape{"E0204", "proven", "borrow.arm-escape"};
inline constexpr Rule discard_owner{"E0205", "proven", "move.discard-owner"};
inline constexpr Rule borrowed_call{"E0213", "proven", "generic.borrowed-call"};
inline constexpr Rule borrowed_type{"E0213", "proven", "generic.borrowed-type"};
inline constexpr Rule ambiguous_function{"E0212", "proven", "borrow.ambiguous-result"};
inline constexpr Rule ambiguous_closure{"E0212", "proven", "borrow.ambiguous-closure-result"};
inline constexpr Rule linear_pending{"E0208", "proven", "linear.pending"};
inline constexpr Rule linear_possible{"E0208", "conservative", "linear.possible-pending"};
inline constexpr Rule linear_rollback{"E0208", "conservative", "linear.rollback"};
inline constexpr Rule linear_pattern{"E0208", "proven", "linear.pattern"};
inline constexpr Rule linear_foreign{"E0208", "proven", "linear.foreign-destructure"};
inline constexpr Rule linear_unused{"E0208", "proven", "linear.unused"};
inline constexpr Rule linear_projection{"E0208", "proven", "linear.projection"};
inline constexpr Rule linear_indirect{"E0208", "proven", "linear.indirect-overwrite"};
inline constexpr Rule linear_storage{"E0208", "proven", "linear.storage"};
inline constexpr Rule frame_loan{"E0209", "conservative", "borrow.frame-suspension"};
inline constexpr Rule ignored_result{"E0301", "proven", "result.unhandled-statement"};
inline constexpr Rule ignored_match{"E0301", "proven", "result.unhandled-match"};
inline constexpr Rule missing_unsafe{"E0830", "proven", "unsafe.missing-block"};
inline constexpr Rule missing_storage_unsafe{"E0601", "proven", "unsafe.c-storage-access"};
inline constexpr Rule foreign_borrow{"E0601", "proven", "unsafe.c-storage-borrow"};
inline constexpr Rule try_contract{"E0302", "proven", "try.no-failure-contract"};
inline constexpr Rule try_operand{"E0302", "proven", "try.non-result"};
inline constexpr Rule try_mismatch{"E0302", "proven", "try.error-mismatch"};
inline constexpr Rule try_allocation{"E0302", "proven", "try.missing-alloc-error"};
inline constexpr Rule transfer_bound{"E0863", "proven", "marker.transfer-bound"};
inline constexpr Rule share_bound{"E0863", "proven", "marker.share-bound"};
inline constexpr Rule marker_inferred{"E0863", "proven", "marker.inferred"};
inline constexpr Rule marker_invariant{"E0863", "proven", "marker.missing-invariant"};
inline constexpr Rule marker_condition{"E0863", "proven", "marker.invalid-condition"};
inline constexpr Rule marker_arguments{"E0863", "proven", "marker.concrete-arguments"};
inline constexpr Rule marker_parameters{"E0863", "proven", "marker.parameter-name"};
inline constexpr Rule reborrow_identity{"E0902", "conservative", "borrow.reborrow-identity"};
inline constexpr Rule returned_origin{"E0902", "conservative", "borrow.returned-origin"};
inline constexpr Rule result_owner{"E0902", "conservative", "borrow.result-owner"};
inline constexpr Rule carried_origin{"E0902", "conservative", "borrow.carried-origin"};
inline constexpr Rule dereference_origin{"E0902", "conservative", "borrow.dereference-origin"};
inline constexpr Rule place_origin{"E0902", "conservative", "borrow.place-origin"};
inline constexpr Rule reference_liveness{"E0902", "conservative", "borrow.reference-liveness"};
inline constexpr Rule task_group{"E0901", "unsupported", "async.task-group"};
inline constexpr Rule module_reexport{"E0901", "unsupported", "import.module-reexport"};
inline constexpr Rule nested_binding{"E0902", "conservative", "borrow.nested-binding"};
inline constexpr Rule nested_parameter{"E0902", "conservative", "borrow.nested-parameter"};
inline constexpr Rule nested_result{"E0902", "conservative", "borrow.nested-result"};
inline constexpr Rule closure_reference{"E0902", "conservative", "borrow.closure-reference"};
inline constexpr Rule mutable_carrier{"E0902", "conservative", "borrow.mutable-carrier"};
inline constexpr Rule generic_carrier{"E0902", "conservative", "borrow.generic-carrier"};
inline constexpr Rule carrier_argument{"E0902", "conservative", "borrow.carrier-argument"};
inline constexpr Rule pointer_store{"E0902", "conservative", "borrow.indirect-store-plan"};
inline constexpr Rule pointer_anchor{"E0902", "conservative", "borrow.pointer-anchor"};
inline constexpr Rule temporary_loan{"E0902", "conservative", "borrow.temporary-loan"};
inline constexpr Rule deferred_loan{"E0902", "conservative", "borrow.deferred-loan"};
inline constexpr Rule move_restore{"E0902", "conservative", "borrow.move-restore"};
inline constexpr Rule indirect_move{"E0902", "conservative", "borrow.indirect-move"};
inline constexpr Rule temporary_field{"E0902", "conservative", "borrow.temporary-field"};
inline constexpr Rule indirect_field{"E0902", "conservative", "borrow.indirect-field"};
inline constexpr Rule deferred_result{"E0902", "conservative", "borrow.deferred-result"};

inline Span signature(const Function& f) {
    return {f.span.start,
            f.body && f.span.start < f.body->span.start && f.body->span.start <= f.span.end
                ? f.body->span.start
                : f.span.end};
}

// Keep the legacy wording for short text and 1.1. Structured views describe the
// limits of path and frame analysis without asserting a proven violation.
inline std::string_view display_message(const Diagnostic& diagnostic, bool structured) {
    if (structured && diagnostic.facts) {
        if (diagnostic.facts->rule == ambiguous_function.name) {
            return "multiple inputs carry borrows. Declare the source or sources of the returned "
                   "borrow with `from`";
        }
        if (diagnostic.facts->rule == ambiguous_closure.name) {
            return "the closure has multiple borrowed inputs and an ambiguous result. Consider "
                   "a named function with an explicit source contract or return owned data";
        }
        if (diagnostic.facts->rule == path_move.name) {
            return "cannot establish that the value is available on every incoming path";
        }
        if (diagnostic.facts->rule == path_field_move.name) {
            return "cannot establish that the field is available on every incoming path";
        }
        if (diagnostic.facts->rule == frame_loan.name) {
            if (diagnostic.facts->operation == "yield") {
                return "cannot rule out a borrow of this generator's own frame across a `yield`; "
                       "the generator may move once suspended. End the borrow before the yield "
                       "or borrow from a parameter outside the frame";
            }
            return "cannot rule out a borrow of this operation's own frame across an `await`; "
                   "the operation may move once suspended. End the borrow before the await "
                   "or borrow from a parameter outside the frame";
        }
    }
    return diagnostic.message;
}

// A command may report "unsupported" for both a missing proof and an
// unimplemented feature. Only the producer knows which one applies.
inline std::string human_summary(const Diagnostic& diagnostic) {
    std::string summary;
    if (diagnostic.facts) {
        const auto& kind = diagnostic.facts->kind;
        if (kind == "conservative") {
            summary = "[analysis limit] ";
        } else if (kind == "proven") {
            summary = "[rule violation] ";
        } else if (kind == "unsupported") {
            summary = "[unsupported feature] ";
        }
    }
    summary += user_text(display_message(diagnostic, true));
    return summary;
}

template <typename Emit> void for_each_help(const Diagnostic& diagnostic, Emit emit) {
    if (!diagnostic.facts) {
        return;
    }
    const auto& facts = *diagnostic.facts;
    // The suspension summary already gives the complete advice for this
    // particular await or yield.
    if (facts.rule == frame_loan.name) {
        return;
    }
    for (const auto& note : facts.notes) {
        if (!note.empty()) {
            emit(user_text(note));
        }
    }
}

inline Diagnostic with_subject(const Source& source, std::string code, std::string message,
                               Span span, DiagnosticSubject subject) {
    Diagnostic diagnostic{std::move(code), std::move(message), span, source.locate(span)};
    diagnostic.subject = std::make_shared<const DiagnosticSubject>(std::move(subject));
    return diagnostic;
}

inline Diagnostic error(const Source& source, Rule rule, Span span, std::string message,
                        std::string operation, std::string note) {
    Diagnostic diagnostic{rule.code, std::move(message), span, source.locate(span)};
    auto& facts = diagnostic.facts.emplace(rule.kind, rule.name, std::move(operation));
    facts.notes.push_back(std::move(note));
    return diagnostic;
}

struct LocalOrigin {
    const char* role;
    Span span;
    std::string message;
};

// Only use spans from this source here. Cross-unit contracts supply an owned
// Location from the declaring unit directly.
[[noreturn]] inline void fail(Source& source, Rule rule, Span span, std::string message,
                              std::string operation, std::string note, std::string place = {},
                              std::initializer_list<LocalOrigin> origins = {}) {
    auto diagnostic =
        error(source, rule, span, std::move(message), std::move(operation), std::move(note));
    auto& facts = *diagnostic.facts;
    facts.place = std::move(place);
    for (const auto& item : origins) {
        if (item.span.start < item.span.end && item.span.end <= source.text.size()) {
            facts.origin.push_back({item.role, source.locate(item.span), item.message});
        }
    }
    source.fail(std::move(diagnostic));
}

[[noreturn]] inline void require_unsafe(Source& source, std::string message, Span span) {
    fail(source, missing_unsafe, span, std::move(message), "unsafe-operation",
         "Verify the operation's safety requirements before introducing an unsafe block.");
}
} // namespace crux::diagnostic_rules
