#pragma once

#include "diagnostics/diagnostic.h"
#include "model/function.h"
#include "source/package_spelling.h"
#include "source/source_file.h"
#include "source/span.h"

#include <array>
#include <initializer_list>
#include <memory>
#include <string>
#include <string_view>
#include <utility>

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
inline constexpr Rule reload_safe_bound{"E0864", "proven", "marker.reload-safe-bound"};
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
inline constexpr Rule async_generator{"E0901", "unsupported", "async.async-generator"};
inline constexpr Rule not_across_await{"E0923", "proven", "async.not-across-await"};
inline constexpr Rule pin_move{"E0211", "proven", "pin.move"};
inline constexpr Rule pin_non_pin_mut{"E0211", "proven", "pin.non-pin-mut"};
inline constexpr Rule pin_untracked{"E0211", "proven", "pin.untracked-place"};
inline constexpr Rule pin_own_unbox{"E0211", "proven", "pin.own-unbox"};
inline constexpr Rule pin_store_ref{"E0211", "proven", "pin.store-ref"};
inline constexpr Rule pin_copy_trait{"E0211", "proven", "pin.fixed-copy-trait"};
inline constexpr Rule visibility_pub_std{"E0003", "proven", "visibility.pub-std"};
inline constexpr Rule visibility_public_keyword{"E0003", "proven", "visibility.public-keyword"};
inline constexpr Rule codegen_inline_keyword{"E0003", "proven", "codegen.inline-keyword"};
inline constexpr Rule unused_import{"W0922", "proven", "import.unused"};
inline constexpr Rule direct_recursion{"W0940", "proven", "recursion.direct"};
inline constexpr Rule explicit_unsafe_block{"W0941", "proven", "unsafe.explicit-block"};
inline constexpr Rule invalid_lint_directive{"W0942", "proven", "lint.invalid-directive"};
inline constexpr Rule safety_missing_tag{"W0932", "proven", "safety.missing-tag"};
inline constexpr Rule safety_invalid_tag{"W0932", "proven", "safety.invalid-tag"};
inline constexpr Rule borrow_redundant_from{"W0933", "proven", "borrow.redundant-from"};
inline constexpr Rule callable_stricter_bound{"W0934", "proven", "callable.stricter-bound"};
inline constexpr Rule callable_redundant_ref{"W0935", "proven", "callable.redundant-ref"};
inline constexpr Rule shadow_deref_member{"W0936", "proven", "shadow.deref-member"};
inline constexpr Rule deprecated_use{"W0937", "proven", "deprecated.use"};
inline constexpr Rule needless_discard{"W0938", "proven", "discard.needless"};
inline constexpr Rule redundant_return_move{"W0939", "proven", "move.redundant-return"};
inline constexpr Rule capability_redundant_unsafe{"W0930", "proven", "capability.redundant-unsafe"};
inline constexpr Rule capability_pub_promise{"W0931", "proven", "capability.pub-promise"};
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
inline Diagnostic make_diagnostic(const Source& source, Rule rule, Span span, std::string message,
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
    return diagnostic;
}

inline Diagnostic make_unsafe_diagnostic(const Source& source, std::string message, Span span) {
    return make_diagnostic(
        source, missing_unsafe, span, std::move(message), "unsafe-operation",
        "Verify the operation's safety requirements before introducing an unsafe block.");
}

// Only use spans from this source here. Cross-unit contracts supply an owned
// Location from the declaring unit directly.
[[noreturn]] inline void fail(Source& source, Rule rule, Span span, std::string message,
                              std::string operation, std::string note, std::string place = {},
                              std::initializer_list<LocalOrigin> origins = {}) {
    source.fail(make_diagnostic(source, rule, span, std::move(message), std::move(operation),
                                std::move(note), std::move(place), origins));
}

[[noreturn]] inline void require_unsafe(Source& source, std::string message, Span span) {
    source.fail(make_unsafe_diagnostic(source, std::move(message), span));
}

struct MigrationGuide {
    const char* series;
    const char* number;
    const char* anchor;
    const char* title;
    std::string id() const {
        return std::string(series) + number;
    }
    bool matches(std::string_view candidate) const {
        const std::string_view s(series);
        const std::string_view n(number);
        return candidate.size() == s.size() + n.size() && candidate.starts_with(s) &&
               candidate.ends_with(n);
    }
};

enum class MigrationKey : size_t {
    L2_3 = 0,
    L0_4,
    L1_3,
    LC1,
    LC2,
    LC3,
    LC5,
    LC6,
    L3_3,
    L3_4,
    L3_7,
    L5_5,
    L5_6,
    L5_7,
    L7_1,
    L7_2,
    L7_5,
    L7_10,
    L7_12,
    L10_0,
    L10_0b,
    L10_3,
    L10_4,
    L10_9,
    L10_10,
    L10_11a,
    L_DX_2,
    L_DX_3,
    L_DX_6,
    L_OWN_5,
    L_OWN_6,
    L_OWN_7,
};

inline constexpr std::array<MigrationGuide, 32> migration_catalog{{
    {"L", "2.3", "l23--read-feature-records-in-capability-reports",
     "Read feature records in capability reports"},
    {"L", "0.4", "l04--remove-frontend-selection", "Remove frontend selection"},
    {"L", "1.3", "l13--update-diagnostic-consumers", "Update diagnostic consumers"},
    {"LC", "1", "lc1--settle-recursive-generic-instances-before-publishing-capabilities",
     "Settle recursive generic instances before publishing capabilities"},
    {"LC", "2", "lc2--rename-local-modules-under-std", "Rename local modules under std"},
    {"LC", "3", "lc3--capability-opt-out-and-redundant-unsafe",
     "Explicit capability opt-outs and redundant impl unsafe removal"},
    {"LC", "5", "lc5-lc7--lc8--sealed-contracts-const-fn-statics-and-interiormut-transfer",
     "Sealed contracts, const fn statics, and InteriorMut Transfer"},
    {"LC", "6", "lc6--explicit-public-capability-promises",
     "Explicit Copy and Plain capability promises on public types"},
    {"L", "3.3", "l33--check-borrowed-results-of-capturing-closures",
     "Borrowed results and source contracts"},
    {"L", "3.4", "l34--check-each-methods-copy-bound", "Check each method's Copy bound"},
    {"L", "3.7", "l37--expression-closure-results", "Language tightening and explicit bounds"},
    {"L", "5.5",
     "l55--standard-library-naming-sweep-try-allocators-duration-iterators-domainerror-to",
     "Standard library naming sweep"},
    {"L", "5.6", "l56--consolidate-stream-traits-and-remove-wrapper-boilerplate",
     "Consolidate stream traits and remove wrapper boilerplate"},
    {"L", "5.7", "l57--extracted-sql-drivers-quich3-smtp-and-policy-helpers-to-packages",
     "Extracted SQL drivers, QUIC, SMTP, and policy helpers to packages"},
    {"L", "7.1", "l71--standardize-stringview-eq-order-and-hash-conformances",
     "Standardize StringView Eq, Order, and Hash conformances"},
    {"L", "7.2", "l-dx7--l72--exclusive-for-over-views-iterator-defaults-and-deref--derefmut",
     "Exclusive for over views, Iterator defaults, and Deref / DerefMut"},
    {"L", "7.5", "l75--sealed-result-methods-and-cause-preserving-adapters",
     "Sealed Result methods and cause-preserving adapters"},
    {"L", "7.10", "l710--callable-fails-signatures-and-closure-bound-hygiene",
     "Callable fails signatures and closure bound hygiene"},
    {"L", "7.12", "l712--surface-keyword-consolidation",
     "Consolidate pub(std), public, inline, and noinline spellings"},
    {"L", "10.0", "l100--check-async-operation-handoffs", "Check async operation handoffs"},
    {"L", "10.0b", "l100b--roll-back-linear-values-on-cancellation",
     "Roll back linear values on cancellation"},
    {"L", "10.3", "l103--rename-taskcontext-to-taskcx-and-split-stdtaskwaker",
     "Rename TaskContext to task::Cx and split std::task::Waker"},
    {"L", "10.4", "l104l108--pinning-async-borrows-async-let-group-cancellation-and-defer-await",
     "Pinning, async borrows, async let, Group, cancellation, and defer await"},
    {"L", "10.9", "l109--reject-lock-guards-across-await",
     "Reject lock guards held across suspension points"},
    {"L", "10.10", "l410--l1010--parallel-body-checking-and-async-ergonomics",
     "Parallel body checking and async ergonomics"},
    {"L", "10.11a", "l1011a--add-timers-and-wake-support-to-custom-reactors",
     "Add timers and wake support to custom reactors"},
    {"L-DX.", "2", "l-dx2--optional-moves-at-return", "Optional moves at return"},
    {"L-DX.", "3", "l-dx3--l-dx6--opt-in-derived-eqhashorder-own-i-and-stdany",
     "Opt-in derived Eq/Hash/Order, own I, and std::any"},
    {"L-DX.", "6", "l-dx3--l-dx6--opt-in-derived-eqhashorder-own-i-and-stdany",
     "Opt-in derived Eq/Hash/Order, own I, and std::any"},
    {"L-OWN.", "5", "l-own5--l-own6--instance-level-borrowedness-unified-containers-and-owned",
     "Instance-level borrowedness, unified containers, and Owned"},
    {"L-OWN.", "6", "l-own5--l-own6--instance-level-borrowedness-unified-containers-and-owned",
     "Instance-level borrowedness, unified containers, and Owned"},
    {"L-OWN.", "7", "l74-l77--l-own7--dynamic-fnonce-lazy-defer-and-union-from-default",
     "Dynamic FnOnce, lazy defer, and union from default"},
}};

inline const MigrationGuide* migration_guide_at(MigrationKey key) {
    return &migration_catalog[static_cast<size_t>(key)];
}

inline const MigrationGuide* find_migration_guide(std::string_view id) {
    for (const auto& entry : migration_catalog) {
        if (entry.matches(id)) {
            return &entry;
        }
    }
    return nullptr;
}

inline bool is_valid_migration_target(std::string_view target) {
    return target == "all" || find_migration_guide(target) != nullptr;
}

inline std::string valid_migration_targets_list() {
    std::string out;
    for (size_t i = 0; i < migration_catalog.size(); ++i) {
        if (i) {
            out += ", ";
        }
        out += migration_catalog[i].id();
    }
    out += ", all";
    return out;
}

inline const MigrationGuide* migration_guide_for(std::string_view rule, std::string_view code) {
    if (rule == "visibility.pub-std" || rule == "visibility.public-keyword" ||
        rule == "codegen.inline-keyword") {
        return migration_guide_at(MigrationKey::L7_12);
    }
    if (rule == "capability.redundant-unsafe" || rule == "marker.missing-invariant" ||
        rule == "marker.inferred") {
        return migration_guide_at(MigrationKey::LC3);
    }
    if (rule == "capability.pub-promise") {
        return migration_guide_at(MigrationKey::LC6);
    }
    if (rule == "borrow.redundant-from") {
        return migration_guide_at(MigrationKey::L_OWN_7);
    }
    if (rule == "callable.stricter-bound" || rule == "callable.redundant-ref") {
        return migration_guide_at(MigrationKey::L7_10);
    }
    if (rule == "shadow.deref-member") {
        return migration_guide_at(MigrationKey::L7_2);
    }
    if (rule == "async.not-across-await") {
        return migration_guide_at(MigrationKey::L10_9);
    }
    if (rule.starts_with("pin.") || rule == "async.task-group" || rule == "async.async-generator") {
        return migration_guide_at(MigrationKey::L10_4);
    }
    if (rule == "marker.concrete-arguments" || rule == "marker.parameter-name" ||
        rule == "marker.invalid-condition") {
        return migration_guide_at(MigrationKey::LC5);
    }
    if (rule == "ownership.ref-type") {
        return migration_guide_at(MigrationKey::L_OWN_6);
    }
    if (rule == "move.consuming-argument" || rule == "move.discard-owner") {
        return migration_guide_at(MigrationKey::L_DX_2);
    }
    if (rule == "borrow.exclusive-while-shared" || rule == "borrow.access-while-exclusive" ||
        rule == "borrow.possible-conflict" || rule == "borrow.exclusive-from-shared" ||
        rule == "move.incoming-path" || rule == "move.field-incoming-path") {
        return migration_guide_at(MigrationKey::L_OWN_7);
    }
    if (rule.starts_with("linear.")) {
        return migration_guide_at(MigrationKey::L10_0b);
    }
    if (rule == "marker.transfer-bound" || rule == "marker.share-bound") {
        return migration_guide_at(MigrationKey::L10_0);
    }
    if (rule.starts_with("borrow.") || rule.starts_with("storage.") ||
        rule.starts_with("generic.")) {
        return migration_guide_at(MigrationKey::L3_3);
    }
    if (rule == "result.constructor" || rule == "type.mismatch" || rule.starts_with("try.")) {
        return migration_guide_at(MigrationKey::L3_7);
    }
    if (code == "E0116") {
        return migration_guide_at(MigrationKey::LC2);
    }
    if (code == "E0205") {
        return migration_guide_at(MigrationKey::L_DX_2);
    }
    if (code == "E0202" || code == "E0203" || code == "W0933") {
        return migration_guide_at(MigrationKey::L_OWN_7);
    }
    if (code == "W0930") {
        return migration_guide_at(MigrationKey::LC3);
    }
    if (code == "W0931") {
        return migration_guide_at(MigrationKey::LC6);
    }
    if (code == "W0934" || code == "W0935") {
        return migration_guide_at(MigrationKey::L7_10);
    }
    if (code == "W0936") {
        return migration_guide_at(MigrationKey::L7_2);
    }
    if (code == "E0211") {
        return migration_guide_at(MigrationKey::L10_4);
    }
    if (code == "E0923") {
        return migration_guide_at(MigrationKey::L10_9);
    }
    if (code == "E0208") {
        return migration_guide_at(MigrationKey::L10_0b);
    }
    if (code == "E0863" || code == "E0865") {
        return migration_guide_at(MigrationKey::L10_0);
    }
    if (code == "E0204" || code == "E0207" || code == "E0212" || code == "E0213" ||
        code == "E0902") {
        return migration_guide_at(MigrationKey::L3_3);
    }
    if (code == "E0102" || code == "E0127" || code == "E0301" || code == "E0302") {
        return migration_guide_at(MigrationKey::L3_7);
    }
    return nullptr;
}
} // namespace crux::diagnostic_rules
