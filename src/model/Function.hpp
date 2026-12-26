#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "abi/CallingConvention.hpp"
#include "language/BuiltinRoles.hpp"
#include "model/Annotation.hpp"
#include "model/Ast.hpp"
#include "model/GenericParam.hpp"
#include "model/StorePlan.hpp"
#include "model/Type.hpp"
#include "source/Span.hpp"

namespace Agni
{

struct Parameter
{
    std::string m_Name;
    Type m_Type;
    Span m_Span;
    bool m_MutableBinding = false;
    int m_Symbol = -1;
    // H2.1b: the body takes `&raw` of this parameter (any projection), so an
    // Indirect one may escape: lowering drops `captures(none)`
    // (history.md#raw-memory Attribute audit, catalogue A23).
    bool m_RawAddress = false;
    // R5.8a (D615): `params name: Slice<T>`, the last parameter; a call packs its
    // trailing arguments into a caller temp array viewed as the Slice.
    bool m_Params = false;
    // L10.4: `pin name: &mut T` / `pin self: &mut Self` pins the caller place at
    // call sites and starts the callee's `&mut` parameter binding with a pin-ref
    // flow fact.
    bool m_Pinning = false;
    // Edition 3 (§5.10): trailing constant parameter default (`port: u16 = 443`).
    // Heap-owned via shared_ptr so Parameter stays copyable across worker/instance clones.
    bool m_HasDefault = false;
    Span m_DefaultSpan = {};
    std::shared_ptr<Expr> m_DefaultExpr;
};
struct ReceiverViewEntry
{
    std::vector<std::string> m_FieldNames;
    std::vector<size_t> m_FieldIndices;
    bool m_Exclusive = false;
    Span m_Span;
};
struct ReceiverView
{
    bool m_Active = false;
    std::vector<ReceiverViewEntry> m_Entries;
};
struct ReplacementCall
{
    std::string m_Callee;
    size_t m_CalleeParameter = 0;
    size_t m_Parameter = 0;
    Span m_Span;
    auto operator==(const ReplacementCall& other) const -> bool
    {
        return m_Callee == other.m_Callee && m_CalleeParameter == other.m_CalleeParameter &&
               m_Parameter == other.m_Parameter;
    }
    auto operator<(const ReplacementCall& other) const -> bool
    {
        if (m_Callee != other.m_Callee)
        {
            return m_Callee < other.m_Callee;
        }
        return m_CalleeParameter != other.m_CalleeParameter ? m_CalleeParameter < other.m_CalleeParameter
                                                            : m_Parameter < other.m_Parameter;
    }
};
struct Function
{
    std::string m_Name;
    std::string m_LinkName;
    // R6a.8: an `extern` / `export C fn`'s directives (`@link::name`).
    std::vector<BuiltinAnnotation> m_Annotations;
    // UA.1: user annotations attached to this function declaration.
    std::vector<UserAnnotation> m_UserAnnotations;
    std::string m_InlineHint;
    std::string m_DestructorTarget;
    std::string m_BorrowFrom;
    // R4b b7: `from p.a.b` field names, resolved to field indices in
    // borrow_field.
    std::vector<std::string> m_BorrowFromFields;
    std::vector<size_t> m_BorrowField;
    // DF.3b slice 8 (D770): a bound `Self.X` (X `ref`) requirement result lies in
    // the loans the
    // `&Self` receiver's referent holds (impls are `from self.field`), like an
    // empty field path.
    bool m_BorrowCarried = false;
    // H9.1a (spec 14, D-C65): `extern C fn f(a: A, ...)`, a C variadic
    // import; calls pass extra arguments checked by the promotion table (E0870).
    bool m_CVariadic = false;
    // H6.1: the calling convention of an `extern` / `export` / body-form fn
    // (`c_abi` below); here, not next to `c_abi`, so it fills padding
    // (clang-analyzer Padding).
    Agni::Abi m_Abi = Agni::Abi::C;
    // R4d d1: the slot of a `&I` call (see dyn_interface); here so it fills
    // padding.
    int m_DynSlot = -1;
    std::optional<size_t> m_BorrowSource;
    // R4-14 (D949): `from a, b, ..` names after the first (borrow_from) and their
    // parameter indices; the result carries the union of every listed input's
    // loans.
    std::vector<std::string> m_BorrowFromMore;
    std::shared_ptr<const std::vector<size_t>> m_BorrowSourcesMore;
    // GE.2 (D-C118): optional field-scoped receiver view written on `self`
    // (`self: &mut T.{...}`). Entries are canonicalized AST tokens `"mut:a.b"` or
    // `"&:a.b"`; `exported_receiver_view` holds the validated field paths seen by
    // cross-module callers, and `inferred_receiver_view` holds the body-inferred
    // view seen by same-module callers.
    Span m_ReceiverViewSpan;
    std::vector<std::string> m_ReceiverViewEntries;
    ReceiverView m_ExportedReceiverView;
    ReceiverView m_InferredReceiverView;
    Span m_Span;
    bool m_PublicSymbol = false;
    bool m_Receiver = false;
    // DF.4a (D-DF2): a by-value `self` method of a `linear struct` in its
    // defining module: its success exits end `self` normally (destructor, then
    // fields) instead of requiring a move.
    bool m_LinearConsumer = false;
    // R5.6a (D838, spec 6 audited APIs): `Arena.create` / `try_create` of the
    // shipped std::memory::arena only (sealed by path, no user annotation):
    // `&self -> &mut T`, each result a fresh place.
    bool m_FreshLoan = false;
    // R4-5 slice 3c (D1034): the shipped `ArenaList.get` (sealed by path): its
    // `&T? from self` result also carries every loan the list holds (the
    // elements' borrows).
    bool m_CarriedView = false;
    // H9.2 (spec 14): the shipped std::dylib `Library.symbol<F>` (sealed by
    // path): F must be an `extern C fn` pointer type or a raw pointer at each
    // call (E0872).
    bool m_ForeignSymbol = false;
    // H9.2b (D-C69): `Library.load_table<T>` / `dylib::resolve_table<T>` (sealed
    // by path): T must be a `reflect c struct` of pub C code / raw pointers at
    // each call, also per generic instance (E0872 names the bad field).
    bool m_ForeignTable = false;
    // Checker-only index. Program verifies the declaration address before use.
    uint8_t m_ReflectSlot = k_ReflectItems.size();
    uint8_t m_ContractSlot = k_ContractItems.size();
    // SA.12 (D-C314, replaces D775's sealed `replace`): from the signature, every
    // `d: &mut T` parameter (`T` ref) with parameters that can deliver a `T`;
    // each call stores their loans into `*d` (a caller local takes them, else the
    // same-loan store, D758). `store_result`: a result typed `T` declared `from
    // d` holds the loans `*d` held (the old value) and the ones the call stores
    // (it may return the new value).
    StorePlan m_StoreInto;
    bool m_StoreResult = false;
    // R8.3 (sealed by path, std::thread): `Scope.start` (scoped_spawn),
    // `thread::scope` (scope_entry); scope_body marks the closure literal given
    // to `thread::scope`, the one function whose inputs a scoped start may borrow
    // (S1).
    bool m_ScopedSpawn = false;
    bool m_ScopeEntry = false;
    bool m_ScopeBody = false;
    // `unsafe fn` (D556): every call needs an `unsafe` block; the body is not one
    // (spec 15).
    bool m_UnsafeFunction = false;
    // L-7 slice 3: `const fn`; const_ready once its checked body passed the v1
    // subset (ConstEval::refused_construct), so constant contexts may run it.
    bool m_ConstFn = false;
    bool m_ConstReady = false;
    bool m_PackageOnly = false; // D1106: declared `pub(pkg)` (public_symbol is set too)
    // H7.4 (spec 15 SIMD rule 7): `@codegen::target_feature(..)` names, as
    // written (checked E0802 by the checker); a call outside a context enabling
    // them is E0851.
    std::vector<std::string> m_TargetFeatures = {};
    // H7.4 slice 2: a closure literal's body may call what its literal's context
    // enables (the enclosing fn's features + has_feature guards): its value
    // exists only once that context ran on this CPU. Set when the literal checks
    // (closures check after their enclosing fn).
    std::vector<std::string> m_InheritedTargetFeatures = {};
    // R6a.1 (spec 14): `extern C fn` (no body, unsafe to call) / `export C fn`:
    // unmangled symbol, C calling convention (lowering/c_abi.cpp), C ABI elements
    // only (E0609). H6.1: Local = the body form `extern <abi> fn f(..) {..}`: an
    // Agni fn (mangled, internal, safe to call) whose own signature uses the
    // foreign convention (`abi`), so its address is an `extern <abi> fn(..)`
    // pointer C code can call.
    enum class CAbi : uint8_t
    {
        None,
        Extern,
        Export,
        Local
    } m_CAbi = CAbi::None;
    // H2.1d (spec 7 "`never` result"): written `: never`; `result` is then `void`
    // (lowering and ABI see a void fn), calls end reachability, the body must not
    // reach its end (E0815).
    bool m_NeverResult = false;
    // R4c c4 (D116): a monomorphized clone of a generic fn (codegen::partition
    // owns it).
    bool m_Instance = false;
    // R9 step 3: `async fn`: a call returns an operation (Structure::async_fn),
    // `await` inside.
    bool m_AsyncFunction = false;
    std::vector<GenericParam> m_Generics; // R4c c1: parsed only, E0901 in the checker
    // R5c.1 (D-R5c.11): a bounded member `fn Owner<T: B>.m` re-spells the owner's
    // params (all, in order, same names) to add bounds; adopt_owner_generics
    // merges them (else E0419). RF2.d.3 (D1071): a bare re-spell `fn Owner<T>.m`
    // (no bounds at all) lands here too, to narrow a `linear` param; its errors
    // are reject_explicit_owner_args's (E0419).
    std::vector<GenericParam> m_OwnerBounds;
    Span m_OwnerBoundsSpan;
    // R4c c5 slice 3 (D476): a method of a generic struct `fn Pair.m(..)` takes
    // the template's parameters as its first `owner_generics` generics (copied in
    // at declare).
    size_t m_OwnerGenerics = 0;
    OptionalType m_MethodType;
    // IS1 A3 / A5: a method meeting a statement `T impl I;` (index in
    // Module::statement_records; desugar_statements).
    std::optional<size_t> m_ConformanceStatement;
    // IS1 A6 (spec 11): further statements of the same target whose interface
    // also requires this name; one `fn T.m` meets every same-named requirement,
    // like the list form.
    std::vector<size_t> m_AlsoImplements;
    // IS1 A1 (spec 20 `receiver`): `fn q::Sq.m` keeps the module-qualified
    // receiver path
    // (`q.Sq`); `fn Vec3.Mul<f32>.mul` keeps the interface qualifier. Plain `fn
    // T.m` sets neither. A3: `fn q::Sq.m` meets a statement's requirement (else
    // E0003, D707); the qualifier stays E0901 until A6.
    OptionalType m_ReceiverPath;
    OptionalType m_ConformanceQualifier;
    // IS1 A6 slice 2: a bound method (`x.m()` on `T: I`) names its bound
    // interface, so an instance dispatches through Program::conformance_methods
    // (qualified members too).
    const Interface* m_BoundInterface = nullptr;
    // R4d d1: the checker's synthetic callee of a `&I` call (Expr::dyn_interface
    // / dyn_slot).
    const Interface* m_DynInterface = nullptr;
    // R9 step 4 (docs/history.md#async 2.1): an `async fn`'s operation type (the
    // frame struct a call returns) and its synthesized `poll` method
    // (Program::async_polls); on that poll fn, `async_body` = the async fn whose
    // body it lowers as a state machine.
    Structure* m_AsyncOp = nullptr;
    Function* m_AsyncPoll = nullptr;
    const Function* m_AsyncBody = nullptr;
    // c7 slice 5 (D737): that bound's written interface args (`T:
    // ops::Mul<f32>`), else null.
    std::shared_ptr<const std::vector<Type>> m_BoundArguments;
    Type m_Result;
    std::vector<Parameter> m_Parameters;
    std::vector<bool> m_ReplacesParameters;
    std::vector<Span> m_ReplacementSpans;
    std::vector<ReplacementCall> m_ReplacementCalls;
    S m_Body;
    // P2 b4 slice 2 (lazy bodies): `lazy_body` non-empty = the lexer skipped this
    // `{..}` body (its module summary named it) and `body` is an empty block over
    // the same bytes until ParseLazyBody() parses it. `body_portable` = the
    // body parses alone exactly as in the file parse (a free, non-generic fn
    // whose body left no parser or module state behind), so a summary may record
    // its span.
    Span m_LazyBody = {};
    bool m_BodyPortable = false;
    // P2 a4b: a module summary this build took skips checking this body
    // (model/body_summaries.h); it is never checked or borrow-checked, so lowering must not
    // copy it into another CGU.
    bool m_SummarySkipped = false;
    // P03: function-level summary reuse skips checking this body inside an edited unit.
    bool m_FnSummarySkipped = false;
    std::vector<TargetPredicate> m_TargetConditions = {};
    // The declaration failed to check (D201): a use of it aborts the using
    // declaration silently, so one error never cascades.
    bool m_Poisoned = false;
    // R5c.1 (D-R5c.10): `fn Slice.m` / `fn u32.m` in a shipped std unit, a sealed
    // method on a built-in type (method_type = the receiver with references
    // stripped).
    bool m_SealedBuiltin = false;
    // SA.6 slice 3 (D-C296): `@runtime::builtin fn f(..);` in shipped std: no
    // body, the compiler provides the semantics. The parser records the marker.
    // Only the checker can bind a slot after verifying the selected unit's
    // provenance.
    bool m_Builtin = false;
    // The unbound sentinel is one past the last slot. Keep it in the padding
    // beside the declaration flags rather than growing every Function.
    static_assert(k_BuiltinRoles.size() <= UINT8_MAX);
    uint8_t m_BuiltinSlot = k_BuiltinRoles.size();
    [[nodiscard]]
    auto BoundBuiltin() const -> BuiltinFamily
    {
        return m_BuiltinSlot < k_BuiltinRoles.size() ? k_BuiltinRoles[m_BuiltinSlot].m_Family : BuiltinFamily::None;
    }
    // UA.4 (L7 / D648): generic `$default$I.m` body template synthesized from an
    // interface method with `{ .. }`, and per-conformance `default_needs_record`
    // when `Self` hits `meta::Record`.
    bool m_DefaultBodyTemplate = false;
    bool m_DefaultNeedsRecord = false;
    bool m_DefaultNeedsEnum = false;
    bool m_HasDefaultBody = false;
    Function* m_DefaultTemplate = nullptr;
    // Parser recovery (R3b.2, D227). placeholder: the signature failed to parse;
    // the name is kept (poisoned) so uses abort silently instead of reporting an
    // unknown name. partial_body: the body needed a resync; the signature checks
    // and stays callable, the body is not checked.
    bool m_Placeholder = false;
    bool m_PartialBody = false;
    // R4b b2 (spec 4): written `=> expr;`; `body` is the desugared `{ return
    // expr; }` (or
    // `{ expr; }` for a plain void result). Tooling only: semantics read `body`.
    bool m_ExpressionBody = false;
    // LD-032: `fn(..) => e` without a result annotation. The checker must type e
    // at the literal before publishing the lifted function's signature.
    bool m_InferClosureResult = false;
    // R4d d2: a lifted closure literal (`$closure<N>`); `closure_outer` = the
    // enclosing params / locals it may capture.
    bool m_Closure = false;
    [[nodiscard]]
    auto IsAsyncClosure() const -> bool
    {
        return m_Closure && m_AsyncFunction;
    }
    std::vector<std::string> m_ClosureOuter;
    // R4d d4 (D751): the `[move x]` capture list, in source order.
    std::vector<std::string> m_ClosureMoves;
    // R4d d3 (D746): the outer names the body uses (computed once, before the
    // body is rewritten); `mutated` = assigned / `&mut`-borrowed / a method
    // receiver of a `var`. A capturing closure gets a hidden first param `$env:
    // &Env` (Fn) or `&mut Env` (FnMut), and each captured `x` in its body reads
    // `*$env.x`.
    struct Capture
    {
        std::string m_Name;
        // FR-46: dotted field projection path relative to the outer local root
        // (e.g. "pair.b"); empty when capturing the whole local (`m_Name`).
        std::string m_Path;
        bool m_Assigned = false, m_Receiver = false, m_Called = false;
        bool m_ByCopy = false;         // d3 slice 3 (D748): a shared borrow held as-is (`$env.x`)
        bool m_WrittenThrough = false; // d3 slice 4: `*x = v` (x itself is not assigned)
        // d3 slice 4 (D749): a `&mut T` capture reborrowed into the env: 1 = `&*x`,
        // 2 = `&mut *x`.
        uint8_t m_Reborrow = 0;
        // d4 (D751): `[move x]`: the env owns the value (field type T, initializer
        // `move x`); `consumed` = the body moves it out (`move x`), so the closure
        // is FnOnce.
        bool m_Moved = false, m_Consumed = false;
        std::vector<std::string> m_Methods; // `x.m(..)` direct method names (receiver decides)
        // H4.6: `g(.., x, ..)` bare argument slots (callee name, index): a `&mut`
        // parameter there makes a `&mut T` capture reborrow exclusively.
        std::vector<std::pair<std::string, size_t>> m_Passed;

        [[nodiscard]]
        auto CapturePath() const -> std::string_view
        {
            return m_Path.empty() ? std::string_view(m_Name) : std::string_view(m_Path);
        }
        [[nodiscard]]
        auto RootName() const -> std::string_view
        {
            const auto k_Path = CapturePath();
            return k_Path.substr(0, k_Path.find('.'));
        }
    };
    std::vector<Capture> m_ClosureCaptures;
    bool m_ClosureScanned = false, m_ClosureRewritten = false;
    bool m_ReceiverViewWritten = false;
    // D110 partial moves: local symbol -> field paths (field indices from the
    // local) that some `move local.f..` in the body moves out, for fields that
    // need cleanup. Recorded by the checker for every such move, reachable or
    // not; lowering gives each a drop flag. Sorted, unique (a vector: a std::map
    // member would make Function's moves throwing).
    std::vector<std::pair<int, std::vector<size_t>>> m_PartialMoves;
    Span m_Doc = {}; // `///` block directly above (doc::attach_doc_comments);
                     // empty = none
    // L3 (D637): a `test "name" [panics Pxxxx] { }` declaration: a void fn of no
    // parameters named `$test<n>` (no user can name it), checked in every build,
    // lowered only by `agni build <source> --test` (LoweringOptions::test).
    // `test_panics` = the expected panic code (D640).
    bool m_Test = false;
    bool m_TestSerial = false;
    bool m_Bench = false;
    bool m_PanicHook = false;
    // Edition 3 (§2.1, §2.5): source-written receiver mode and associated `::` head flag.
    // Stored in the 4-byte padding before m_TestName so sizeof(Function) remains unchanged.
    enum class WrittenReceiverMode : uint8_t
    {
        None = 0,
        Shared = 1,
        Mutable = 2,
        ByValue = 3,
        FieldView = 4,
    };
    WrittenReceiverMode m_WrittenReceiverMode = WrittenReceiverMode::None;
    bool m_AssociatedSyntax = false;
    // Edition 3 (§2.3, §2.4): true when a Beta2026 `::` prefix before `.member` or `::member`
    // has >=2 segments without explicit `<Args>` (`fn A::B.m` / `fn A::B::m`), so sema resolves
    // whether `A::B` is `module::Type` or `Type::Interface` without parser symbol lookup.
    bool m_AmbiguousColonQualifier = false;
    std::string m_TestName, m_TestPanics;
    std::vector<std::string> m_TestTags;
};

inline auto RequiredParameterCount(const Function& f) noexcept -> size_t
{
    size_t count = 0;
    for (const auto& p : f.m_Parameters)
    {
        if (p.m_HasDefault)
        {
            break;
        }
        ++count;
    }
    return count;
}

inline auto HasParameterDefaults(const Function& f) noexcept -> bool
{
    for (const auto& p : f.m_Parameters)
    {
        if (p.m_HasDefault)
        {
            return true;
        }
    }
    return false;
}

inline auto TaskPolicy(const Function& f) -> std::string_view
{
    for (const auto& a : f.m_Annotations)
    {
        if (a.m_Space == "task")
        {
            return a.m_Name;
        }
    }
    return {};
}

} // namespace Agni
