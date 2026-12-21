#pragma once

#include "diagnostics/Diagnostic.hpp"
#include "model/Function.hpp"
#include "source/PackageSpelling.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"

#include <array>
#include <initializer_list>
#include <memory>
#include <string>
#include <string_view>
#include <utility>

namespace Agni::DiagnosticRules
{
// Rules describe a failing check. The code alone cannot establish its certainty.
struct Rule
{
    const char* m_Code;
    const char* m_Kind;
    const char* m_Name;
};

inline constexpr Rule k_LiveShared{"E0202", "proven", "borrow.exclusive-while-shared"};
inline constexpr Rule k_LiveExclusive{"E0202", "proven", "borrow.access-while-exclusive"};
inline constexpr Rule k_PossibleConflict{"E0202", "conservative", "borrow.possible-conflict"};
inline constexpr Rule k_SharedSource{"E0202", "proven", "borrow.exclusive-from-shared"};
inline constexpr Rule k_PathMove{"E0203", "conservative", "move.incoming-path"};
inline constexpr Rule k_PathFieldMove{"E0203", "conservative", "move.field-incoming-path"};
inline constexpr Rule k_ConsumeArgument{"E0205", "proven", "move.consuming-argument"};
inline constexpr Rule k_UnknownType{"E0100", "proven", "resolution.unknown-type"};
inline constexpr Rule k_UnknownFunction{"E0100", "proven", "resolution.unknown-function"};
inline constexpr Rule k_UnknownBinding{"E0100", "proven", "resolution.unknown-binding"};
inline constexpr Rule k_UnknownConstant{"E0100", "proven", "resolution.unknown-constant"};
inline constexpr Rule k_TypeMismatch{"E0102", "proven", "type.mismatch"};
inline constexpr Rule k_ResultConstructor{"E0102", "proven", "result.constructor"};
inline constexpr Rule k_BorrowTransferCapture{"E0204", "proven", "borrow.transfer-capture"};
inline constexpr Rule k_StorageOwnedRefStruct{"E0207", "proven", "storage.owned-ref-struct"};
inline constexpr Rule k_StorageOwnedBorrow{"E0204", "proven", "storage.owned-borrow"};
inline constexpr Rule k_StorageBoxedCapture{"E0207", "proven", "storage.boxed-capture"};
inline constexpr Rule k_BorrowMissingInput{"E0204", "proven", "borrow.missing-input"};
inline constexpr Rule k_BorrowExclusiveInput{"E0204", "proven", "borrow.exclusive-input"};
inline constexpr Rule k_StorageBoxedRefStruct{"E0207", "proven", "storage.boxed-ref-struct"};
inline constexpr Rule k_BorrowClosureResult{"E0204", "proven", "borrow.closure-result"};
inline constexpr Rule k_StorageGlobalRefStruct{"E0207", "proven", "storage.global-ref-struct"};
inline constexpr Rule k_StorageGlobalBorrow{"E0204", "proven", "storage.global-borrow"};
inline constexpr Rule k_StorageStaticRefStruct{"E0207", "proven", "storage.static-ref-struct"};
inline constexpr Rule k_StorageStaticBorrow{"E0204", "proven", "storage.static-borrow"};
inline constexpr Rule k_StorageNestedRefStruct{"E0207", "proven", "storage.nested-ref-struct"};
inline constexpr Rule k_StorageBorrowedField{"E0204", "proven", "storage.borrowed-field"};
inline constexpr Rule k_StorageBorrowedLayout{"E0207", "proven", "storage.borrowed-layout"};
inline constexpr Rule k_StorageSelfReference{"E0207", "proven", "storage.self-reference"};
inline constexpr Rule k_StorageRefStructReference{"E0207", "proven", "storage.ref-struct-reference"};
inline constexpr Rule k_StorageRefPayload{"E0207", "proven", "storage.ref-payload"};
inline constexpr Rule k_StorageBorrowedPayload{"E0204", "proven", "storage.borrowed-payload"};
inline constexpr Rule k_BorrowSourceWithoutBorrow{"E0204", "proven", "borrow.source-without-borrow"};
inline constexpr Rule k_BorrowInvalidInput{"E0204", "proven", "borrow.invalid-input"};
inline constexpr Rule k_BorrowDuplicateInput{"E0204", "proven", "borrow.duplicate-input"};
inline constexpr Rule k_BorrowInvalidField{"E0204", "proven", "borrow.invalid-field"};
inline constexpr Rule k_BorrowUnborrowedField{"E0204", "proven", "borrow.unborrowed-field"};
inline constexpr Rule k_BorrowEscapingClosure{"E0204", "proven", "borrow.escaping-closure"};
inline constexpr Rule k_BorrowNestedClosure{"E0204", "proven", "borrow.nested-closure"};
inline constexpr Rule k_BorrowAssociatedType{"E0204", "proven", "borrow.associated-type"};
inline constexpr Rule k_BorrowLendingImplementation{"E0204", "proven", "borrow.lending-implementation"};
inline constexpr Rule k_BorrowLendingRequirement{"E0204", "proven", "borrow.lending-requirement"};
inline constexpr Rule k_BorrowMixedSourcePath{"E0204", "proven", "borrow.mixed-source-path"};
inline constexpr Rule k_BorrowReturnReceiver{"E0204", "proven", "borrow.return-receiver"};
inline constexpr Rule k_BorrowIndexedStore{"E0204", "proven", "borrow.indexed-store"};
inline constexpr Rule k_BorrowSameLoanStore{"E0204", "proven", "borrow.same-loan-store"};
inline constexpr Rule k_BorrowSameLoanCall{"E0204", "proven", "borrow.same-loan-call"};
inline constexpr Rule k_BorrowIndirectStore{"E0204", "proven", "borrow.indirect-store"};
inline constexpr Rule k_BorrowStoreArgument{"E0204", "conservative", "borrow.store-argument"};
inline constexpr Rule k_BorrowNonstaticResult{"E0204", "proven", "borrow.nonstatic-result"};
inline constexpr Rule k_BorrowReturnInput{"E0204", "proven", "borrow.return-input"};
inline constexpr Rule k_PossibleReturnSource{"E0204", "conservative", "borrow.possible-return-source"};
inline constexpr Rule k_BorrowSplitResult{"E0204", "proven", "borrow.split-result"};
inline constexpr Rule k_BorrowStorageEscape{"E0204", "proven", "borrow.storage-escape"};
inline constexpr Rule k_BorrowTemporaryReceiver{"E0204", "proven", "borrow.temporary-receiver"};
inline constexpr Rule k_BorrowScopeEscape{"E0204", "proven", "borrow.scope-escape"};
inline constexpr Rule k_BorrowScopedInput{"E0204", "proven", "borrow.scoped-input"};
inline constexpr Rule k_BorrowDeferredTemporary{"E0204", "proven", "borrow.deferred-temporary"};
inline constexpr Rule k_BorrowArmEscape{"E0204", "proven", "borrow.arm-escape"};
inline constexpr Rule k_DiscardOwner{"E0205", "proven", "move.discard-owner"};
inline constexpr Rule k_BorrowedCall{"E0213", "proven", "generic.borrowed-call"};
inline constexpr Rule k_BorrowedType{"E0213", "proven", "generic.borrowed-type"};
inline constexpr Rule k_AmbiguousFunction{"E0212", "proven", "borrow.ambiguous-result"};
inline constexpr Rule k_AmbiguousClosure{"E0212", "proven", "borrow.ambiguous-closure-result"};
inline constexpr Rule k_LinearPending{"E0208", "proven", "linear.pending"};
inline constexpr Rule k_LinearPossible{"E0208", "conservative", "linear.possible-pending"};
inline constexpr Rule k_LinearRollback{"E0208", "conservative", "linear.rollback"};
inline constexpr Rule k_LinearPattern{"E0208", "proven", "linear.pattern"};
inline constexpr Rule k_LinearForeign{"E0208", "proven", "linear.foreign-destructure"};
inline constexpr Rule k_LinearUnused{"E0208", "proven", "linear.unused"};
inline constexpr Rule k_LinearProjection{"E0208", "proven", "linear.projection"};
inline constexpr Rule k_LinearIndirect{"E0208", "proven", "linear.indirect-overwrite"};
inline constexpr Rule k_LinearStorage{"E0208", "proven", "linear.storage"};
inline constexpr Rule k_IgnoredResult{"E0301", "proven", "result.unhandled-statement"};
inline constexpr Rule k_IgnoredMatch{"E0301", "proven", "result.unhandled-match"};
inline constexpr Rule k_MissingUnsafe{"E0830", "proven", "unsafe.missing-block"};
inline constexpr Rule k_MissingStorageUnsafe{"E0601", "proven", "unsafe.c-storage-access"};
inline constexpr Rule k_ForeignBorrow{"E0601", "proven", "unsafe.c-storage-borrow"};
inline constexpr Rule k_TryContract{"E0302", "proven", "try.no-failure-contract"};
inline constexpr Rule k_TryOperand{"E0302", "proven", "try.non-result"};
inline constexpr Rule k_TryMismatch{"E0302", "proven", "try.error-mismatch"};
inline constexpr Rule k_TryAllocation{"E0302", "proven", "try.missing-alloc-error"};
inline constexpr Rule k_TransferBound{"E0863", "proven", "marker.transfer-bound"};
inline constexpr Rule k_ShareBound{"E0863", "proven", "marker.share-bound"};
inline constexpr Rule k_ReloadSafeBound{"E0864", "proven", "marker.reload-safe-bound"};
inline constexpr Rule k_MarkerInferred{"E0863", "proven", "marker.inferred"};
inline constexpr Rule k_MarkerInvariant{"E0863", "proven", "marker.missing-invariant"};
inline constexpr Rule k_MarkerCondition{"E0863", "proven", "marker.invalid-condition"};
inline constexpr Rule k_MarkerArguments{"E0863", "proven", "marker.concrete-arguments"};
inline constexpr Rule k_MarkerParameters{"E0863", "proven", "marker.parameter-name"};
inline constexpr Rule k_ReborrowIdentity{"E0902", "conservative", "borrow.reborrow-identity"};
inline constexpr Rule k_ReturnedOrigin{"E0902", "conservative", "borrow.returned-origin"};
inline constexpr Rule k_ResultOwner{"E0902", "conservative", "borrow.result-owner"};
inline constexpr Rule k_CarriedOrigin{"E0902", "conservative", "borrow.carried-origin"};
inline constexpr Rule k_DereferenceOrigin{"E0902", "conservative", "borrow.dereference-origin"};
inline constexpr Rule k_PlaceOrigin{"E0902", "conservative", "borrow.place-origin"};
inline constexpr Rule k_ReferenceLiveness{"E0902", "conservative", "borrow.reference-liveness"};
inline constexpr Rule k_TaskGroup{"E0901", "unsupported", "async.task-group"};
inline constexpr Rule k_AsyncGenerator{"E0901", "unsupported", "async.async-generator"};
inline constexpr Rule k_NotAcrossAwait{"E0923", "proven", "async.not-across-await"};
inline constexpr Rule k_PinMove{"E0211", "proven", "pin.move"};
inline constexpr Rule k_PinNonPinMut{"E0211", "proven", "pin.non-pin-mut"};
inline constexpr Rule k_PinUntracked{"E0211", "proven", "pin.untracked-place"};
inline constexpr Rule k_PinOwnUnbox{"E0211", "proven", "pin.own-unbox"};
inline constexpr Rule k_PinStoreRef{"E0211", "proven", "pin.store-ref"};
inline constexpr Rule k_PinCopyTrait{"E0211", "proven", "pin.fixed-copy-trait"};
inline constexpr Rule k_VisibilityPubStd{"E0003", "proven", "visibility.pub-std"};
inline constexpr Rule k_VisibilityPublicKeyword{"E0003", "proven", "visibility.public-keyword"};
inline constexpr Rule k_CodegenInlineKeyword{"E0003", "proven", "codegen.inline-keyword"};
inline constexpr Rule k_UnusedImport{"W0922", "proven", "import.unused"};
inline constexpr Rule k_DirectRecursion{"W0940", "proven", "recursion.direct"};
inline constexpr Rule k_ExplicitUnsafeBlock{"W0941", "proven", "unsafe.explicit-block"};
inline constexpr Rule k_InvalidLintDirective{"W0942", "proven", "lint.invalid-directive"};
inline constexpr Rule k_SafetyMissingTag{"W0932", "proven", "safety.missing-tag"};
inline constexpr Rule k_SafetyInvalidTag{"W0932", "proven", "safety.invalid-tag"};
inline constexpr Rule k_BorrowRedundantFrom{"W0933", "proven", "borrow.redundant-from"};
inline constexpr Rule k_CallableStricterBound{"W0934", "proven", "callable.stricter-bound"};
inline constexpr Rule k_CallableRedundantRef{"W0935", "proven", "callable.redundant-ref"};
inline constexpr Rule k_ShadowDerefMember{"W0936", "proven", "shadow.deref-member"};
inline constexpr Rule k_DeprecatedUse{"W0937", "proven", "deprecated.use"};
inline constexpr Rule k_NeedlessDiscard{"W0938", "proven", "discard.needless"};
inline constexpr Rule k_RedundantReturnMove{"W0939", "proven", "move.redundant-return"};
inline constexpr Rule k_CapabilityRedundantUnsafe{"W0930", "proven", "capability.redundant-unsafe"};
inline constexpr Rule k_CapabilityPubPromise{"W0931", "proven", "capability.pub-promise"};
inline constexpr Rule k_ModuleReexport{"E0901", "unsupported", "import.module-reexport"};
inline constexpr Rule k_NestedBinding{"E0902", "conservative", "borrow.nested-binding"};
inline constexpr Rule k_NestedParameter{"E0902", "conservative", "borrow.nested-parameter"};
inline constexpr Rule k_NestedResult{"E0902", "conservative", "borrow.nested-result"};
inline constexpr Rule k_ClosureReference{"E0902", "conservative", "borrow.closure-reference"};
inline constexpr Rule k_MutableCarrier{"E0902", "conservative", "borrow.mutable-carrier"};
inline constexpr Rule k_GenericCarrier{"E0902", "conservative", "borrow.generic-carrier"};
inline constexpr Rule k_CarrierArgument{"E0902", "conservative", "borrow.carrier-argument"};
inline constexpr Rule k_PointerStore{"E0902", "conservative", "borrow.indirect-store-plan"};
inline constexpr Rule k_PointerAnchor{"E0902", "conservative", "borrow.pointer-anchor"};
inline constexpr Rule k_TemporaryLoan{"E0902", "conservative", "borrow.temporary-loan"};
inline constexpr Rule k_DeferredLoan{"E0902", "conservative", "borrow.deferred-loan"};
inline constexpr Rule k_MoveRestore{"E0902", "conservative", "borrow.move-restore"};
inline constexpr Rule k_IndirectMove{"E0902", "conservative", "borrow.indirect-move"};
inline constexpr Rule k_TemporaryField{"E0902", "conservative", "borrow.temporary-field"};
inline constexpr Rule k_IndirectField{"E0902", "conservative", "borrow.indirect-field"};
inline constexpr Rule k_DeferredResult{"E0902", "conservative", "borrow.deferred-result"};

inline auto Signature(const Function& f) -> Span
{
    return {f.m_Span.m_Start,
            f.m_Body && f.m_Span.m_Start < f.m_Body->m_Span.m_Start && f.m_Body->m_Span.m_Start <= f.m_Span.m_End
                ? f.m_Body->m_Span.m_Start
                : f.m_Span.m_End};
}

// Keep the legacy wording for short text and 1.1. Structured views describe the
// limits of path and frame analysis without asserting a proven violation.
inline auto DisplayMessage(const Diagnostic& diagnostic, bool structured) -> std::string_view
{
    if (structured && diagnostic.m_Facts)
    {
        if (diagnostic.m_Facts->m_Rule == k_AmbiguousFunction.m_Name)
        {
            return "multiple inputs carry borrows. Declare the source or sources of the returned "
                   "borrow with `from`";
        }
        if (diagnostic.m_Facts->m_Rule == k_AmbiguousClosure.m_Name)
        {
            return "the closure has multiple borrowed inputs and an ambiguous result. Consider "
                   "a named function with an explicit source contract or return owned data";
        }
        if (diagnostic.m_Facts->m_Rule == k_PathMove.m_Name)
        {
            return "cannot establish that the value is available on every incoming path";
        }
        if (diagnostic.m_Facts->m_Rule == k_PathFieldMove.m_Name)
        {
            return "cannot establish that the field is available on every incoming path";
        }
    }
    return diagnostic.m_Message;
}

// A command may report "unsupported" for both a missing proof and an
// unimplemented feature. Only the producer knows which one applies.
inline auto HumanSummary(const Diagnostic& diagnostic) -> std::string
{
    std::string summary;
    if (diagnostic.m_Facts)
    {
        const auto& kind = diagnostic.m_Facts->m_Kind;
        if (kind == "conservative")
        {
            summary = "[analysis limit] ";
        }
        else if (kind == "proven")
        {
            summary = "[rule violation] ";
        }
        else if (kind == "unsupported")
        {
            summary = "[unsupported feature] ";
        }
    }
    summary += UserText(DisplayMessage(diagnostic, true));
    return summary;
}

template <typename Emit>
void ForEachHelp(const Diagnostic& diagnostic, Emit emit)
{
    if (!diagnostic.m_Facts)
    {
        return;
    }
    const auto& facts = *diagnostic.m_Facts;
    for (const auto& note : facts.m_Notes)
    {
        if (!note.empty())
        {
            emit(UserText(note));
        }
    }
}

inline auto WithSubject(const Source& source, std::string code, std::string message, Span span,
                        DiagnosticSubject subject) -> Diagnostic
{
    Diagnostic diagnostic{std::move(code), std::move(message), span, source.Locate(span)};
    diagnostic.m_Subject = std::make_shared<const DiagnosticSubject>(std::move(subject));
    return diagnostic;
}

inline auto Error(const Source& source, Rule rule, Span span, std::string message, std::string operation,
                  std::string note) -> Diagnostic
{
    Diagnostic diagnostic{rule.m_Code, std::move(message), span, source.Locate(span)};
    auto& facts = diagnostic.m_Facts.emplace(rule.m_Kind, rule.m_Name, std::move(operation));
    facts.m_Notes.push_back(std::move(note));
    return diagnostic;
}

struct LocalOrigin
{
    const char* m_Role;
    Span m_Span;
    std::string m_Message;
};

// Only use spans from this source here. Cross-unit contracts supply an owned
// Location from the declaring unit directly.
inline auto MakeDiagnostic(const Source& source, Rule rule, Span span, std::string message, std::string operation,
                           std::string note, std::string place = {}, std::initializer_list<LocalOrigin> origins = {})
    -> Diagnostic
{
    auto diagnostic = Error(source, rule, span, std::move(message), std::move(operation), std::move(note));
    if (!diagnostic.m_Facts)
    {
        diagnostic.m_Facts.emplace();
    }
    auto& facts = *diagnostic.m_Facts;
    facts.m_Place = std::move(place);
    for (const auto& item : origins)
    {
        if (item.m_Span.m_Start < item.m_Span.m_End && item.m_Span.m_End <= source.m_Text.size())
        {
            facts.m_Origin.push_back({item.m_Role, source.Locate(item.m_Span), item.m_Message});
        }
    }
    return diagnostic;
}

inline auto MakeUnsafeDiagnostic(const Source& source, std::string message, Span span) -> Diagnostic
{
    return MakeDiagnostic(source, k_MissingUnsafe, span, std::move(message), "unsafe-operation",
                          "Verify the operation's safety requirements before introducing an unsafe block.");
}

struct MigrationGuide
{
    const char* m_Series;
    const char* m_Number;
    const char* m_Anchor;
    const char* m_Title;
    [[nodiscard]]
    auto Id() const -> std::string
    {
        return std::string(m_Series) + m_Number;
    }
    [[nodiscard]]
    auto Matches(std::string_view candidate) const -> bool
    {
        const std::string_view k_S(m_Series);
        const std::string_view k_N(m_Number);
        return candidate.size() == k_S.size() + k_N.size() && candidate.starts_with(k_S) && candidate.ends_with(k_N);
    }
};

enum class MigrationKey : size_t
{
    L23 = 0,
    L04,
    L13,
    LC1,
    LC2,
    LC3,
    LC5,
    LC6,
    L33,
    L34,
    L37,
    L55,
    L56,
    L57,
    L71,
    L72,
    L75,
    L710,
    L712,
    L100,
    L100b,
    L103,
    L104,
    L109,
    L1010,
    L1011a,
    LDx2,
    LDx3,
    LDx6,
    LOwn5,
    LOwn6,
    LOwn7,
};

inline constexpr std::array<MigrationGuide, 32> k_MigrationCatalog{{
    {"L", "2.3", "l23--read-feature-records-in-capability-reports", "Read feature records in capability reports"},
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
    {"L", "3.3", "l33--check-borrowed-results-of-capturing-closures", "Borrowed results and source contracts"},
    {"L", "3.4", "l34--check-each-methods-copy-bound", "Check each method's Copy bound"},
    {"L", "3.7", "l37--expression-closure-results", "Language tightening and explicit bounds"},
    {"L", "5.5", "l55--standard-library-naming-sweep-try-allocators-duration-iterators-domainerror-to",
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
    {"L", "10.0b", "l100b--roll-back-linear-values-on-cancellation", "Roll back linear values on cancellation"},
    {"L", "10.3", "l103--rename-taskcontext-to-taskcx-and-split-stdtaskwaker",
     "Rename TaskContext to task::Cx and split std::task::Waker"},
    {"L", "10.4", "l104l108--pinning-async-borrows-async-let-group-cancellation-and-defer-await",
     "Pinning, async borrows, async let, Group, cancellation, and defer await"},
    {"L", "10.9", "l109--reject-lock-guards-across-await", "Reject lock guards held across suspension points"},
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

inline auto MigrationGuideAt(MigrationKey key) -> const MigrationGuide*
{
    return &k_MigrationCatalog[static_cast<size_t>(key)];
}

inline auto FindMigrationGuide(std::string_view id) -> const MigrationGuide*
{
    for (const auto& entry : k_MigrationCatalog)
    {
        if (entry.Matches(id))
        {
            return &entry;
        }
    }
    return nullptr;
}

inline auto IsValidMigrationTarget(std::string_view target) -> bool
{
    return target == "all" || target == "oo-syntax" || FindMigrationGuide(target) != nullptr;
}

inline auto ValidMigrationTargetsList() -> std::string
{
    std::string out;
    for (size_t i = 0; i < k_MigrationCatalog.size(); ++i)
    {
        if (i)
        {
            out += ", ";
        }
        out += k_MigrationCatalog[i].Id();
    }
    out += ", oo-syntax, all";
    return out;
}

inline auto MigrationGuideFor(std::string_view rule, std::string_view code) -> const MigrationGuide*
{
    if (rule == "visibility.pub-std" || rule == "visibility.public-keyword" || rule == "codegen.inline-keyword")
    {
        return MigrationGuideAt(MigrationKey::L712);
    }
    if (rule == "capability.redundant-unsafe" || rule == "marker.missing-invariant" || rule == "marker.inferred")
    {
        return MigrationGuideAt(MigrationKey::LC3);
    }
    if (rule == "capability.pub-promise")
    {
        return MigrationGuideAt(MigrationKey::LC6);
    }
    if (rule == "borrow.redundant-from")
    {
        return MigrationGuideAt(MigrationKey::LOwn7);
    }
    if (rule == "callable.stricter-bound" || rule == "callable.redundant-ref")
    {
        return MigrationGuideAt(MigrationKey::L710);
    }
    if (rule == "shadow.deref-member")
    {
        return MigrationGuideAt(MigrationKey::L72);
    }
    if (rule == "async.not-across-await")
    {
        return MigrationGuideAt(MigrationKey::L109);
    }
    if (rule.starts_with("pin.") || rule == "async.task-group" || rule == "async.async-generator")
    {
        return MigrationGuideAt(MigrationKey::L104);
    }
    if (rule == "marker.concrete-arguments" || rule == "marker.parameter-name" || rule == "marker.invalid-condition")
    {
        return MigrationGuideAt(MigrationKey::LC5);
    }
    if (rule == "ownership.ref-type")
    {
        return MigrationGuideAt(MigrationKey::LOwn6);
    }
    if (rule == "move.consuming-argument" || rule == "move.discard-owner")
    {
        return MigrationGuideAt(MigrationKey::LDx2);
    }
    if (rule == "borrow.exclusive-while-shared" || rule == "borrow.access-while-exclusive" ||
        rule == "borrow.possible-conflict" || rule == "borrow.exclusive-from-shared" || rule == "move.incoming-path" ||
        rule == "move.field-incoming-path")
    {
        return MigrationGuideAt(MigrationKey::LOwn7);
    }
    if (rule.starts_with("linear."))
    {
        return MigrationGuideAt(MigrationKey::L100b);
    }
    if (rule == "marker.transfer-bound" || rule == "marker.share-bound")
    {
        return MigrationGuideAt(MigrationKey::L100);
    }
    if (rule.starts_with("borrow.") || rule.starts_with("storage.") || rule.starts_with("generic."))
    {
        return MigrationGuideAt(MigrationKey::L33);
    }
    if (rule == "result.constructor" || rule == "type.mismatch" || rule.starts_with("try."))
    {
        return MigrationGuideAt(MigrationKey::L37);
    }
    if (code == "E0116")
    {
        return MigrationGuideAt(MigrationKey::LC2);
    }
    if (code == "E0205")
    {
        return MigrationGuideAt(MigrationKey::LDx2);
    }
    if (code == "E0202" || code == "E0203" || code == "W0933")
    {
        return MigrationGuideAt(MigrationKey::LOwn7);
    }
    if (code == "W0930")
    {
        return MigrationGuideAt(MigrationKey::LC3);
    }
    if (code == "W0931")
    {
        return MigrationGuideAt(MigrationKey::LC6);
    }
    if (code == "W0934" || code == "W0935")
    {
        return MigrationGuideAt(MigrationKey::L710);
    }
    if (code == "W0936")
    {
        return MigrationGuideAt(MigrationKey::L72);
    }
    if (code == "E0211")
    {
        return MigrationGuideAt(MigrationKey::L104);
    }
    if (code == "E0923")
    {
        return MigrationGuideAt(MigrationKey::L109);
    }
    if (code == "E0208")
    {
        return MigrationGuideAt(MigrationKey::L100b);
    }
    if (code == "E0863" || code == "E0865")
    {
        return MigrationGuideAt(MigrationKey::L100);
    }
    if (code == "E0204" || code == "E0207" || code == "E0212" || code == "E0213" || code == "E0902")
    {
        return MigrationGuideAt(MigrationKey::L33);
    }
    if (code == "E0102" || code == "E0127" || code == "E0301" || code == "E0302")
    {
        return MigrationGuideAt(MigrationKey::L37);
    }
    return nullptr;
}
} // namespace Agni::DiagnosticRules
