#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "language/Capabilities.hpp"
#include "model/Annotation.hpp"
#include "model/Ast.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/Type.hpp"
#include "model/WideConstant.hpp"
#include "source/Span.hpp"

namespace Agni
{

struct Constant
{
    std::string m_Name, m_LinkName;
    Type m_Type;
    E m_Expr;
    Span m_Span;
    bool m_PublicSymbol = false;
    int m_Symbol = -1;
    std::vector<TargetPredicate> m_TargetConditions = {};
    bool m_Poisoned = false;    // failed to check; uses abort silently (D201)
    bool m_Placeholder = false; // failed to parse; kept by name, poisoned (R3b.2, D227)
    bool m_Late = false;        // D671 layout-query const: checked after signatures (D690)
    Span m_Doc = {};            // `///` block directly above (doc::attach_doc_comments);
                                // empty = none
};
// RF1.c (D1029): a static view constant's literal (`const B: Slice<u8> =
// @build::embed(..)`, `const N: StringView = "x"`): each use of the constant is
// this literal; else nullptr.
inline auto StaticViewLiteral(const Constant& c) -> const Expr*
{
    const Expr& x = *c.m_Expr;
    const bool k_View = x.m_Literal == Expr::Literal::Bytes || x.m_Literal == Expr::Literal::Text ||
                        x.m_Literal == Expr::Literal::CText || x.m_Literal == Expr::Literal::WText ||
                        x.m_Literal == Expr::Literal::DirEntries;
    return x.m_Kind == Expr::Kind::Integer && k_View ? &x : nullptr;
}
// PF1.c (P-007): a composite constant (`const ZERO: f32[4] = [0.0; 4]`, a
// struct literal of constants): no global; each use is a copy of its checked
// literal tree. RF2.d.2 (F-041): a `null` of an optional type (`target: Key? =
// null`) is one too.
inline auto CompositeConstant(const Constant& c) -> bool
{
    const Expr& x = *c.m_Expr;
    return !x.m_Constant && !x.m_FloatingConstant &&
           (x.m_Kind == Expr::Kind::ArrayLiteral || x.m_Kind == Expr::Kind::ArrayRepeat ||
            x.m_Kind == Expr::Kind::Initializer || x.m_Kind == Expr::Kind::Variant ||
            ((x.m_Kind == Expr::Kind::Null || x.m_Kind == Expr::Kind::Present) &&
             c.m_Type.m_Form == Type::Form::Optional));
}
struct Import
{
    std::string m_Path, m_Alias;
    Span m_Span;
    std::vector<TargetPredicate> m_TargetConditions = {};
    bool m_PublicSymbol = false; // R5.3d `pub import a::X;`: re-exports X (same identity)
    std::string m_CHeader = {};  // G0.3 Phase 2B: header spec for `import c` / `@import_c`
};
struct Field
{
    std::string m_Name;
    Type m_Type;
    Span m_Span;
    bool m_PublicSymbol = false;
    // D1106: `pub(pkg)` (public_symbol is set too): other packages see the field
    // as private.
    bool m_PackageOnly = false;
    Span m_Doc = {}; // `///` block directly above (doc::attach_doc_comments);
                     // empty = none
    std::vector<BuiltinAnnotation> m_Annotations = {};
    std::vector<UserAnnotation> m_UserAnnotations = {};
    // RF1.a (spec section 9 field defaults): `name: T = const_expr;` -- the
    // parser adds the hidden module constant `default_constant_name(struct,
    // field)` holding the value.
    bool m_HasDefault = false;
};
struct Expr;
// RF1.j (F-016, D1028): the root pointer place of a checked pointer-method
// chain
// (`p.cast<u8>()`, `p.add(n).cast<u8>()`): a local / parameter or a field path
// of one (no index), else nullptr. An unanchored raw view of the chain borrows
// that place.
auto RawViewPointerRoot(const Expr& pointer) -> const Expr*;
// RF1.a: the hidden constant of a field default (`$` keeps it out of user
// namespaces).
inline auto DefaultConstantName(const std::string& structure, const std::string& field) -> std::string
{
    return "$default$" + structure + '$' + field;
}
struct Module;
struct Structure
{
    Function* m_Destructor = nullptr;
    // R4c c5 slice 5: an instance of a generic struct keeps its destructor on the
    // template.
    [[nodiscard]]
    auto HasDestructor() const -> bool
    {
        return m_Destructor || (m_InstanceOf && m_InstanceOf->m_Destructor);
    }
    // R4c c2 slice 2: methods from `impl I for T` in I's module (not T's), by
    // method name, with the module that defines them (for visibility). The
    // checker's signature pass fills it. Allocated on first use: a map member
    // would make Structure's moves throwing.
    std::unique_ptr<std::map<std::string, std::pair<Function*, const Module*>>> m_InterfaceMethods;
    // R4c c5 (D471): a generic template's unit and its fields as written
    // (instances re-resolve them with the arguments bound); an instance's
    // template and its concrete arguments.
    Unit* m_GenericUnit = nullptr;
    const Structure* m_InstanceOf = nullptr;
    size_t m_InstanceDepth = 0; // D481: instance nesting through args (`Holder<Holder<u8>>` = 2)
    // R4d d3 (D746): the anonymous ref struct of a capturing closure literal
    // (fields = the captures as `&T` / `&mut T`); calling a value of it calls
    // `closure` with `&v` / `&mut v`.
    Function* m_Closure = nullptr;
    // R9 step 3 (docs/history.md#async 2.1): the anonymous operation type a call
    // of this `async fn` returns (no fields until the async transform lays out
    // its frame).
    const Function* m_AsyncFn = nullptr;
    // R9 step 4 (async_transform.cpp): the frame's slots: field 0 is the `$state`
    // word; each local symbol of the body (parameters, bindings, temporaries,
    // awaited children) has a value field and, when it needs cleanup, a drop-flag
    // field (`flag`; SIZE_MAX = none). The drop glue drops exactly the
    // flagged-live fields, so dropping in any state cancels (R9-3).
    struct AsyncSlot
    {
        int m_Symbol = -1;
        size_t m_Value = 0, m_Flag = SIZE_MAX;
    };
    std::vector<AsyncSlot> m_AsyncSlots = {};
    // The number of suspension points (await states) of the body; `$state` = 0
    // before the first poll, k at await k, async_done after completion.
    size_t m_AsyncStates = 0;
    static constexpr uint32_t k_AsyncDone = 0xFFFFFFFFu;
    Span m_Span;
    Span m_Doc = {}; // `///` block directly above (doc::attach_doc_comments);
                     // empty = none
    std::vector<Field> m_Fields;
    std::vector<GenericParam> m_Generics; // R4c c5: type params (Type::Form::Parameter fields)
    std::vector<Type> m_WrittenFields = {};
    std::vector<Type> m_InstanceArgs = {};
    std::vector<TargetPredicate> m_TargetConditions = {};
    std::vector<BuiltinAnnotation> m_Annotations = {};
    std::vector<UserAnnotation> m_UserAnnotations = {};
    // UA.1: bitmask of valid targets declared by `@meta::annotation(...)` (0 =
    // not an annotation). Bits: 0=struct, 1=enum, 2=field, 3=variant, 4=fn.
    uint8_t m_MetaAnnotationTargets = 0;
    struct CEnumMember
    {
        std::string m_Name,
            m_Value; // value = the integer literal as written (sign included)
        Span m_Span;
    };
    std::vector<CEnumMember> m_CEnumMembers = {};
    std::vector<std::string> m_LinearConsumers = {}; // DF.4a: `T.m` names E0208 suggests (D-DF2)
    std::string m_Name, m_ModuleName;
    Type m_Type;
    bool m_PublicSymbol = false;
    // Made while a check phase visited units[0] (Program::checking_unit), for a
    // use in it, or outside any phase: forget_root_checking drops root-only
    // instances (when !non_root_used).
    bool m_RootMade = false;
    bool m_NonRootUsed = false;
    bool m_Poisoned = false;    // failed to check; uses abort silently (D201)
    bool m_Placeholder = false; // failed to parse; kept by name, poisoned (R3b.2, D227)
    // H3.1b2 (D-C57): `c struct`: target C layout (natural C = native order +
    // natural alignment until packed / bits land), C-compatible fields only, no
    // destructor (E0609).
    bool m_CLayout = false;
    // L-7 slice 1 (spec 13): `reflect struct`; std::reflect::info / fields name
    // it (D1052).
    bool m_Reflect = false;
    // H3.1b3 (D701): `c union` (c_layout too): every member at offset 0, size =
    // max rounded to max align, member access unsafe (E0612), an initializer
    // names exactly one member.
    bool m_CUnion = false;
    // R4b b6 (D113, spec 6): `ref struct`: borrowed fields allowed, storage
    // limited (E0207).
    bool m_RefStruct = false;
    // L2.1 (D633): anonymous structural tuple record (`(A, B, ...)`, fields
    // `"0"`, `"1"`, ...).
    bool m_Tuple = false;
    // DF.4a (spec 9 Linear): `linear struct`: every value must be consumed
    // (E0208).
    bool m_Linear = false;
    bool m_ClosureMutable = false;
    // R4d d4 (D751): the body moves an owned capture out: FnOnce, the closure fn
    // takes the env by value and a call consumes the closure.
    bool m_ClosureOnce = false;
    // H3.1c (spec section 5, D-C63): `distinct D: T;` = a nominal record of one
    // hidden field `repr: T` that lowers to T itself (size / align / call ABI =
    // T, never a wrapper). Built via `D.from_repr(t)`, read via `d.repr()`; `==`
    // / `!=` from T, nothing else.
    bool m_Distinct = false;
    // R6a.7 slice 3 (spec 14 C enums): `c enum E[: T] { a = 1, .. }` = a distinct
    // E: T (T = c_int unless spelled, D-C240) that is open: `E.from_raw(t)` /
    // `e.raw()` (from_repr / repr too), `E.a` constants, `== != & | ^` within E,
    // a match needs `_` (E0604).
    bool m_CEnum = false;
    // R6a.7 slice 3 (spec 14 incomplete types): `c opaque N;` = no size, fields
    // or value; only `N*` / `const N*` (E0607 elsewhere).
    bool m_COpaque = false;
    // H4.1 (spec 12 rule 7, history.md#memory-model E): `impl unsafe Share` /
    // `impl unsafe Transfer` in the declaration's list: every instance has the
    // marker whatever its fields hold.
    bool m_UnsafeShare = false, m_UnsafeTransfer = false, m_UnsafeReloadSafe = false;
    bool m_NotShare = false, m_NotTransfer = false, m_NotReloadSafe = false, m_NotCopy = false;
    Span m_NotShareSpan = {}, m_NotTransferSpan = {}, m_NotReloadSafeSpan = {}, m_NotCopySpan = {};
    bool m_PromisedCopy = false, m_PromisedPlain = false;
    Span m_PromisedCopySpan = {}, m_PromisedPlainSpan = {};
    // H4.1b (D-H4.2): the conditional statement `S<T: Transfer> impl unsafe
    // Share;` grants the marker to an instance whose argument i has the markers
    // needs[i] names (MarkerNeed bits). Empty with the flag set = every instance
    // (the list form).
    std::vector<uint8_t> m_ShareNeeds = {}, m_TransferNeeds = {}, m_ReloadSafeNeeds = {};
    std::vector<uint8_t> m_CopyNeeds = {}, m_PlainNeeds = {};
    CapFormulas m_CapFormulas = {};
    bool m_SnapshotHydrated = false;
};
struct Variant
{
    std::string m_Name;
    Span m_Span;
    std::vector<Field> m_Fields;
    Span m_Doc = {};      // `///` block directly above (doc::attach_doc_comments);
                          // empty = none
    bool m_Wraps = false; // R4b b3: `name wraps E` (fields = {cause: E})
    // H5.4b (Rhift H5-2): a gated variant. An inactive one keeps its place (its
    // discriminant, D-H5.10) with no payload, and every use of it is an
    // unresolved name (D-H5.11).
    std::vector<TargetPredicate> m_TargetConditions = {};
    bool m_Inactive = false;
    std::vector<UserAnnotation> m_UserAnnotations = {};
    std::shared_ptr<const Expr> m_Discriminant = {};
    bool m_HasDiscriminant = false;
    Wide m_DiscriminantValue = 0;
};
struct Enumeration
{
    std::string m_Name, m_ModuleName;
    Type m_Type;
    Span m_Span;
    OptionalType m_ReprType = std::nullopt;
    Span m_ReprSpan = {};
    // Edition 3 (§3.1): single unqualified/qualified `enum E: Name { ... }` without `impl`
    // in Beta2026; sema distinguishes a valid integer backing type from a direct interface
    // conformance without guessing from capitalization in the parser.
    OptionalType m_ColonSingleTarget = std::nullopt;
    Span m_ColonSingleSpan = {};
    [[nodiscard]]
    auto HasBackingInt() const -> bool
    {
        return m_ReprType.HasValue();
    }
    std::vector<Variant> m_Variants;
    std::vector<BuiltinAnnotation> m_Annotations = {};
    std::vector<UserAnnotation> m_UserAnnotations = {};
    std::vector<GenericParam> m_Generics; // R4c c5: type params (Type::Form::Parameter payloads)
    // R4c c5 (D471): as Structure (written payload types per variant, in field
    // order).
    Unit* m_GenericUnit = nullptr;
    std::vector<std::vector<Type>> m_WrittenFields = {};
    const Enumeration* m_InstanceOf = nullptr;
    std::vector<Type> m_InstanceArgs = {};
    size_t m_InstanceDepth = 0; // D481: as Structure
    // c5 slice 7 (D486): `drop fn Opt(self: &mut Self)`; instances keep it on the
    // template.
    Function* m_Destructor = nullptr;
    [[nodiscard]]
    auto HasDestructor() const -> bool
    {
        return m_Destructor || (m_InstanceOf && m_InstanceOf->m_Destructor);
    }
    std::vector<TargetPredicate> m_TargetConditions = {};
    Span m_Doc = {}; // `///` block directly above (doc::attach_doc_comments);
                     // empty = none
    Span m_NotShareSpan = {}, m_NotTransferSpan = {}, m_NotReloadSafeSpan = {}, m_NotCopySpan = {};
    Span m_PromisedCopySpan = {}, m_PromisedPlainSpan = {};
    std::vector<uint8_t> m_ShareNeeds = {}, m_TransferNeeds = {}, m_ReloadSafeNeeds = {};
    std::vector<uint8_t> m_CopyNeeds = {}, m_PlainNeeds = {};
    CapFormulas m_CapFormulas = {};
    // Result shapes only (Program::result_shapes; D242). `import_phase`:
    // the earliest check phase (Program::phase_*) in which a unit other than
    // units[0] resolved it; a root-created shape with one survives a root
    // recheck, marked `reclaim` by forget_root_checking until the new root
    // resolves it. `root_seen`: the recheck's root resolved it (its first
    // resolution decides who a full check would create it with).
    int m_ImportPhase = 5; // Program::phase_never
    bool m_PublicSymbol = false;
    // Made while a check phase visited units[0] (Program::checking_unit), for a
    // use in it, or outside any phase: forget_root_checking drops root-only
    // instances (when !non_root_used).
    bool m_RootMade = false;
    bool m_NonRootUsed = false;
    // R4-13 (D948, spec 6): `ref enum`: payloads may borrow, storage limited as a
    // ref struct.
    bool m_RefEnum = false;
    // R4-13 (spec 9 Linear): `linear [ref] enum`: every value must be consumed
    // (E0208).
    bool m_Linear = false;
    bool m_Poisoned = false;    // failed to check; uses abort silently (D201)
    bool m_Placeholder = false; // failed to parse; kept by name, poisoned (R3b.2, D227)
    bool m_Reclaim = false;
    bool m_RootSeen = false;
    bool m_PostCheckOnly = false; // Created post-check by partition()'s instance_result_shape
    // H4.1: as Structure (`enum E impl unsafe Share { .. }`); H4.1b conditions
    // too.
    bool m_UnsafeShare = false, m_UnsafeTransfer = false, m_UnsafeReloadSafe = false;
    bool m_NotShare = false, m_NotTransfer = false, m_NotReloadSafe = false, m_NotCopy = false;
    bool m_PromisedCopy = false, m_PromisedPlain = false;
    bool m_SnapshotHydrated = false;
};
// H4.1b: the markers a conditional override or promise needs of one type
// argument.
inline constexpr uint8_t k_MarkerNeedShare = 1U;
inline constexpr uint8_t k_MarkerNeedTransfer = 2U;
inline constexpr uint8_t k_MarkerNeedReloadSafe = 4U;
inline constexpr uint8_t k_MarkerNeedCopy = 8U;
inline constexpr uint8_t k_MarkerNeedPlain = 16U;
struct GlobalDeclaration
{
    std::string m_Name;
    Span m_Span;
    OptionalType m_Annotation;
    E m_Initializer; // null for `extern C let / var` (R6a.7 slice 4)
    // R6a.7 slice 4 (spec 14 Foreign storage): `extern C let / var name: T;`, a C
    // global the program reads (and for `var` writes) in unsafe code; `type` =
    // the resolved T, the symbol = name. `dllimport` = `@link::dllimport`
    // (Windows: through `__imp_name`, D-C241).
    Type m_Type = {};
    // R6a.8: the C symbol (`@link::name("sym")`, else name); set by the checker.
    std::string m_LinkName = {};
    std::vector<TargetPredicate> m_TargetConditions = {};
    std::vector<BuiltinAnnotation> m_Annotations = {};
    std::vector<UserAnnotation> m_UserAnnotations = {};
    // UA.1: bitmask of valid targets declared by `@meta::annotation(...)` (0 =
    // not an annotation). Bits: 0=struct, 1=enum, 2=field, 3=variant, 4=fn.
    uint8_t m_MetaAnnotationTargets = 0;
    Span m_Doc = {}; // `///` block directly above (doc::attach_doc_comments);
                     // empty = none
    bool m_MutableBinding = false, m_PublicSymbol = false;
    bool m_CExtern = false, m_Dllimport = false, m_Poisoned = false;
    // H4.3 (spec 12 rule 8): `static NAME: T = init;`. The checker fills `image`
    // (the initializer's bytes, size_of<T> long; empty = all zero), `align` (T's
    // alignment raised by
    // `@layout::align`) and `writable` (T holds an InteriorMut: .data / .bss,
    // else .rodata). R8.5: `per_thread` = `thread_local static` (one copy per
    // thread, LLVM thread_local).
    bool m_IsStatic = false, m_Writable = false, m_PerThread = false;
    std::uint64_t m_Size = 0, m_Align = 1;
    std::string m_Image = {};
    size_t m_Unit = 0; // the defining unit (program.units index), set by the checker
};
// R4c c2 (spec 11): `type Name;` in an interface (no type) / `type Name = T;`
// in an impl.
struct AssociatedType
{
    std::string m_Name;
    OptionalType m_Type;
    Span m_Span;
    OptionalType m_Resolved = {};      // checker: an impl's `type Name = X;` target (D475)
    bool m_Ref = false;                // DF.3b (D124): `ref type Name;` (an impl may give a
                                       // borrowed type)
    Span m_Doc = {};                   // `///` block directly above (doc::attach_doc_comments);
                                       // empty = none
    size_t m_Head = std::string::npos; // interface member: start of `[ref] type`;
                                       // npos = unset
    // R4-2 (D1013): `type Name: B1 + B2;` = one parameter named Name holding the
    // written bounds (parser), resolved once in the interface's unit (checker,
    // `bound_resolved`).
    mutable std::vector<GenericParam> m_Bound = {};
    mutable bool m_BoundResolved = false;
};
// R4-11 (D1011): `const NAME: T;` in an interface; a conformance gives `const
// X.NAME: T = v;`.
struct AssociatedConst
{
    std::string m_Name;
    Type m_Type;
    Span m_Span;
    Span m_Doc = {};
    size_t m_Head = std::string::npos; // start of `const`
    OptionalType m_Resolved = {};      // checker: `type` in the interface's unit
};
// `[pub] interface I { fn m(self: &Self, ..): R; type Item; }`: requirement
// signatures only (bodies are empty statements); `Self` / `Self.Name` stay
// unresolved, the impl check substitutes the implementing type.
struct Interface
{
    std::string m_Name, m_ModuleName;
    Span m_Span;
    bool m_PublicSymbol = false;
    // Edition 3 (§3.2): explicit parent interfaces (`interface Living: Damageable, Healable`).
    struct ParentInterface
    {
        Type m_Type;
        Span m_Span;
        const Interface* m_Resolved = nullptr;
        std::vector<Type> m_Args;
    };
    struct EffectiveSlot
    {
        const Interface* m_Interface = nullptr;
        size_t m_RequirementIndex = 0;
        std::vector<Type> m_Args = {};
    };
    std::vector<ParentInterface> m_Parents = {};
    // Deterministic flattened vtable slot order (own + transitive deduplicated parents).
    // Empty when the interface has no parents (slots map 1:1 to m_Requirements).
    std::vector<EffectiveSlot> m_EffectiveSlots = {};
    std::vector<GenericParam> m_Generics; // E0901 until c3
    std::vector<Function> m_Requirements;
    std::vector<AssociatedType> m_Types;
    std::vector<AssociatedConst> m_Constants = {}; // R4-11
    std::vector<TargetPredicate> m_TargetConditions = {};
    bool m_Poisoned = false;
    bool m_Placeholder = false;
    // R5.7b (D840): `unsafe interface I` = implementing it is the unsafe act;
    // every conformance writes `impl unsafe I` (E0422 without), calls stay safe.
    bool m_UnsafeInterface = false;
    Span m_Doc = {};
    std::vector<BuiltinAnnotation> m_Annotations = {};
    [[nodiscard]]
    auto HasAsyncRequirement() const -> bool
    {
        return std::ranges::any_of(m_Requirements,
                                   [](const Function& r)
                                   {
                                       return r.m_AsyncFunction;
                                   });
    }
};
// A module-level `static_assert(cond, "msg");` item: expr = the Call; span =
// annotations through
// `;`. `@target::..` conditions gate it like any item (c-static-assert-ed4:
// were dropped).
struct StaticAssertion
{
    E m_Expr;
    Span m_Span;
    std::vector<TargetPredicate> m_TargetConditions = {};
};
// IS1 A3 / A5 (D715, D724): the checker's record of one statement `T impl I;`
// (desugar_statements makes it once per parse;
// ConformanceDecl::statement_record). The module's `fn T.m` methods are
// ordinary functions in Module::functions (Function::conformance_statement =
// index here), so method lookup finds them like inherent ones; `types` = its
// `type T.Name = X;` definitions (checked in check_statements).
struct StatementRecord
{
    Type m_InterfaceType, m_Target;
    Span m_Span, m_InterfaceSpan, m_TargetSpan;
    std::vector<AssociatedType> m_Types;
    std::vector<TargetPredicate> m_TargetConditions = {};
    // D-C294: foreign generic / `Option` conditional conformance head parameters.
    std::vector<GenericParam> m_StatementGenerics = {};
    OptionalType m_ResolvedTarget; // set by the checker's signature pass
    bool m_Poisoned = false;
    bool m_UnsafeMarker = false; // the statement's `impl unsafe I` (R5.7b, D840)
};
// IS1 A1 (spec 11 / 20 `conf_list`, `conformance_stmt`): one `impl [unsafe]
// I<..>` item of a struct / enum head (`struct T impl I, J { .. }`) or of a
// module-scope statement
// (`u32 impl Hash;`, statement = true). A2 checks list items
// (check_conformances); A3 checks a statement through a StatementRecord
// (desugar_statements, D700 placement).
struct ConformanceDecl
{
    Type m_InterfaceType, m_Target;
    Span m_Span, m_InterfaceSpan, m_TargetSpan;
    Span m_StatementSpan = {};
    bool m_UnsafeMarker = false;
    bool m_Negated = false;
    bool m_Statement = false;
    std::vector<TargetPredicate> m_TargetConditions = {};
    // H4.1b (D-H4.2): a bounded statement head `Mutex<T: Transfer> impl ..;`
    // (target = `Mutex`).
    std::vector<GenericParam> m_StatementGenerics = {};
    Span m_Doc = {};                    // a statement's `///` block (the marker invariant;
                                        // doc::attach_doc_comments)
    OptionalType m_ResolvedTarget = {}; // checker (A2)
    // IS1 A3: a statement's Module::statement_records index (checker, once per
    // parse).
    std::optional<size_t> m_StatementRecord = {};
    // A list item's declaration: index in Module::structures
    // (Module::enumerations when owner_enumeration); its generics (`struct
    // Wrap<T> impl Tag<T>`) are in scope in the interface arguments. Unset for
    // statements. Invariant: the index stays valid because a module's declaration
    // vectors are append-only after parse (check_conformances asserts the indexed
    // declaration's name equals target.name).
    std::optional<size_t> m_Owner = {};
    bool m_OwnerEnumeration = false;
    bool m_Poisoned = false;
    // Edition 3 (§4.1): explicit field delegation (`struct Player: Living(health)`).
    std::string m_DelegateField;
    Span m_DelegateSpan = {};
};
// IS1 A1 (spec 20 `assoc_def`): `type T.Name = X;` / `type T.I<A>.Name = X;` at
// module scope. owner = the receiver path (`q.Sq` for `q::Sq`); interface = the
// qualifier when written.
struct AssociatedDefinition
{
    Type m_Owner;
    OptionalType m_Interface;
    std::string m_Name;
    Type m_Type;
    Span m_Span;
    std::vector<TargetPredicate> m_TargetConditions = {};
    OptionalType m_Resolved = {}; // checker (A2)
    // IS1 A3: copied into a statement's StatementRecord::types (checked there).
    bool m_Statement = false;
    bool m_Poisoned = false;
};
// `[pub] type Name = Target;`: a transparent name for Target, resolved on first
// use in the declaring unit and memoized; `active` detects cycles.
struct TypeAlias
{
    std::string m_Name;
    Type m_Target;
    Span m_Span;
    bool m_PublicSymbol = false;
    std::vector<TargetPredicate> m_TargetConditions = {};
    std::vector<GenericParam> m_Generics = {}; // R4c c1: parsed only, E0901 in the checker
    OptionalType m_Resolved = {};
    bool m_Active = false;
    // After resolution: 1 + deepest alias chain the target names; structural
    // depth of `resolved`.
    size_t m_Level = 0;
    size_t m_Depth = 0;
    // Nested result positions of `resolved`, counted with multiplicity
    // (saturating).
    size_t m_ResultPositions = 0;
    bool m_Poisoned = false;    // failed to check; uses abort silently (D201)
    bool m_Placeholder = false; // failed to parse; kept by name, poisoned (R3b.2, D227)
    Span m_Doc = {};            // `///` block directly above (doc::attach_doc_comments);
                                // empty = none
};

} // namespace Agni
