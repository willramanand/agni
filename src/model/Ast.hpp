#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "base/Interner.hpp"
#include "model/Annotation.hpp"
#include "model/Arena.hpp"
#include "model/GenericParam.hpp"
#include "model/StorePlan.hpp"
#include "model/Type.hpp"
#include "model/TypeName.hpp"
#include "model/WideConstant.hpp"
#include "source/Span.hpp"

namespace Agni
{

struct Source;
struct MatchArm;
struct Function;
struct Structure;
// R4c c4 (D116): a call to a generic fn and its bound type arguments (concrete
// outside generic bodies; inside one they may mention the caller's own
// parameters until the instance clone substitutes them).
struct InstanceCall
{
    const Function* m_Generic = nullptr;
    std::vector<Type> m_Args;
};

// Globally unique monotonic identity for every Expr instance (never copied on
// clone/move/assignment so heap address reuse can never alias pointer-keyed caches).
struct ExprIdentity
{
    uint64_t m_Value = Next();

    static auto Next() noexcept -> uint64_t
    {
        static std::atomic<uint64_t> nextThread{1};
        static constexpr uint64_t k_SeqLimit = uint64_t{1} << 44u;
        thread_local uint64_t prefix = (nextThread.fetch_add(1, std::memory_order_relaxed) & 0xFFFFFu) << 44u;
        thread_local uint64_t seq = 0;
        if (++seq >= k_SeqLimit)
        {
            prefix = (nextThread.fetch_add(1, std::memory_order_relaxed) & 0xFFFFFu) << 44u;
            seq = 1;
        }
        return prefix | seq;
    }

    ExprIdentity() noexcept = default;
    ExprIdentity(const ExprIdentity&) noexcept : m_Value(Next())
    {
    }
    ExprIdentity(ExprIdentity&&) noexcept : m_Value(Next())
    {
    }
    auto operator=(const ExprIdentity&) noexcept -> ExprIdentity&
    {
        m_Value = Next();
        return *this;
    }
    auto operator=(ExprIdentity&&) noexcept -> ExprIdentity&
    {
        m_Value = Next();
        return *this;
    }
    ~ExprIdentity() = default;
};

struct Expr
{
    enum class Kind
    {
        Integer,
        Float,
        Boolean,
        Name,
        Call,
        Unary,
        Binary,
        Cast,
        Initializer,
        Member,
        Null,
        Present,
        OptionalTest,
        Borrow,
        Dereference,
        Move,
        MethodCall,
        Temporary,
        PlaceValue,
        New,
        Variant,
        Match,
        Try,
        // R9 step 3: `await op`, args = {op}; the operation's result (`R` / `R
        // fails E`).
        Await,
        ArrayLiteral,
        ArrayRepeat,
        Index,
        Length,
        // `base.slice(start, end)`: args = {base place, start, end}; the result is
        // a view.
        Subslice,
        // `&raw place` / `&raw mut place` (spec 15 Raw memory rule 2): text "&raw"
        // or
        // "&raw mut"; args = {place}. The place's address as `const T*` / `T*`,
        // never a loan.
        RawAddress,
        // H2.2a built-in pointer method (history.md#raw-memory Provenance
        // lowering): text = the method
        // (`add`, `wrapping_sub`, `diff`, `addr`, `with_addr`, `expose_provenance`,
        // `cast`, ..); args = {receiver pointer, operand?}. Made by the checker
        // from a MethodCall.
        PointerMethod
    };
    Kind m_Kind{};
    Span m_Span;
    std::string m_Text;
    std::vector<AstPtr<Expr>> m_Args;
    std::vector<AstPtr<MatchArm>> m_Arms;
    // Copy-update record initializer tail (`Settings { tickets: 2, ..base }`):
    // kept outside `m_Args` so `m_FieldNames`, `m_FieldIndices`, and `m_Args`
    // stay aligned; distinct from `m_RestDefaults` (bare `..`).
    AstPtr<Expr> m_UpdateBase;
    Span m_UpdateBaseSpan;
    // `[v; count]` repeat count: a constant expression kept outside `args` so
    // value walkers (borrowing, liveness, lowering) never evaluate it.
    std::shared_ptr<const Expr> m_Count;
    // cast_type: a Cast's target; on a `T.name(..)` bound Call (R4-1) the type
    // parameter T.
    Type m_Type;
    CompactType m_CastType;
    WideConstant m_Constant;
    std::optional<double> m_FloatingConstant;
    int m_Symbol = -1;
    int m_DynSlot = -1; // R4d d1: see dyn_interface; R4d d2: fn_pointer_slot below
    // R4d d2: dyn_slot == fn_pointer_slot marks a Name that is a named function's
    // address (link_name = the function, type = its `fn(..)` pointer type) and a
    // Call through a function pointer (args[0] = the pointer value, then the
    // arguments; link_name empty).
    static constexpr int k_FnPointerSlot = -2;
    // (Small fields sit beside `symbol` so Expr carries no padding hole:
    // clang-analyzer Padding.)
    bool m_Parenthesized = false;
    // D667: a value read of a place rooted at a raw `*p` (`let r = *p`, `(*p)[i]`
    // as a value); a generic instance re-checks that the copied type holds no
    // borrow.
    bool m_RawValueRead = false;
    // L1 (D632): an Index written with a range, `xs[a..b]` (args base, start [,
    // end]); the checker makes it a Subslice. Two args = no end (`xs[a..]`, to
    // the length).
    bool m_RangeIndex = false;
    // RF1.a (D1026): an Initializer ending in `..` (`{ width: 1280, .. }`): every
    // omitted field takes its default (omission works without it too; `..`
    // documents it).
    bool m_RestDefaults = false;
    // Integer spelled as a char literal (`'a'`: char) or byte literal (`b'a'`:
    // u8); `text` is then the decimal scalar value. Text: a string literal
    // (`"..."`, R2 step 3) typed `StringView`; `text` holds the decoded UTF-8
    // bytes and there is no integer constant. `@build::embed_text` is one too.
    // Bytes: `@build::embed("file")` typed `Slice<u8>`; `text` holds the file's
    // bytes (L4). CText / WText: `c"..."` / `w"..."` (R6a.9f) typed CStr / WStr;
    // `text` holds the decoded UTF-8 bytes without the NUL (lowering appends it;
    // WText encodes UTF-16 there). DirEntries: `@build::embed_dir("dir")` typed
    // `Slice<(StringView, Slice<u8>)>`; `args` holds pairs of (Text path, Bytes
    // content) expressions populated by the loader.
    enum class Literal : uint8_t
    {
        Number,
        Char,
        Byte,
        Text,
        Bytes,
        CText,
        WText,
        DirEntries
    } m_Literal = Literal::Number;
    // The `type_args` (below) were written before a later `.member`
    // (`Pair<u8>.make()`): they belong to the type, not to a generic method
    // (`Holder.pick<i32>()`, D468).
    bool m_TypeArgsOnType = false;
    // The parser wrote the impl target for `Self` here (impl method body): a
    // generic target becomes its parametric instance in adopt_owner_generics (c5
    // slice 7).
    bool m_SelfSpelled = false;
    // R5.8a (D615): a Borrow the checker built around an ArrayLiteral of a
    // `params` call's trailing arguments: the literal types itself from the
    // view's element and the result is always the `Slice<T>` view of a caller
    // temp array.
    bool m_ParamsPack = false;
    size_t m_TreeDepth = 1;
    size_t m_ModuleSegments = 0;
    ExprIdentity m_NodeId;
    [[nodiscard]]
    auto NodeId() const noexcept -> uint64_t
    {
        return m_NodeId.m_Value;
    }
    // `size_of<T>()`, `ArrayList<u8>::create()`: explicit type arguments on a Name
    // (spec section 11 expression rule, D560); refused by the checker (E0901)
    // until generics are checked.
    std::shared_ptr<const TypeArguments> m_TypeArgs;
    // Edition 3 (§2.4, §5.5, P02): when both owner and member type arguments are written
    // (`Store<User>::map<Key>(...)`), owner arguments live here and member arguments in m_TypeArgs.
    std::shared_ptr<const TypeArguments> m_OwnerTypeArgs;
    std::shared_ptr<const InstanceCall> m_InstanceCall; // R4c c4: set on a generic fn's call
    // IS1 A6 slice 2: a bound call's interface (Function::bound_interface), else
    // nullptr.
    const Interface* m_BoundInterface = nullptr;
    // R4d d1: a dynamic call through `&I` / `&mut I` (args[0] = the fat
    // receiver): the interface and the requirement's vtable slot; link_name is
    // empty. A coercion `&T` ->
    // `&I` is a Cast typed interface_reference() whose link_name = the vtable
    // symbol and field_names = the slot functions' link names ("" = a slot not
    // callable through `&I`). (dyn_slot sits beside `symbol` so Expr carries no
    // padding hole.)
    const Interface* m_DynInterface = nullptr;
    // R4d d1b: on such a Cast from a generic instance, the instance each slot
    // links to (index-aligned with field_names; nullptr = a plain fn). A Cast
    // whose link_name is empty coerces a type parameter: the instance clone
    // resolves the vtable (codegen/instances.cpp).
    std::shared_ptr<const std::vector<std::shared_ptr<const InstanceCall>>> m_DynSlotCalls;
    // c7 slice 5 (D737): the bound's written interface args
    // (Function::bound_arguments).
    std::shared_ptr<const std::vector<Type>> m_BoundArguments;
    std::optional<size_t> m_BorrowSource;
    std::vector<size_t> m_BorrowField; // R4b b7: `from p.field` path of the callee
    // R4-14 (D949): the callee's further `from a, b` sources
    // (Function::borrow_sources_more).
    std::shared_ptr<const std::vector<size_t>> m_BorrowSourcesMore;
    // H3.2a: a place inside a packed record whose guaranteed alignment is below
    // its type's natural one (0 = naturally aligned); a reference to it is E0833.
    uint64_t m_PackedAlign = 0;
    // H3.3a: a Member naming a `@layout::bits(W)` field: its W (0 = not a
    // bitfield); no
    // `&` / `&mut` / `&raw` (E0833).
    uint64_t m_BitWidth = 0;
    // SA.12 (D-C314): the callee's store plan (Function::store_into) and its `T
    // from d` result (Function::store_result).
    StorePlan m_StoreInto;
    std::vector<std::string> m_FieldNames;
    std::vector<size_t> m_FieldIndices;
    // R4b b3 (spec 8): a `try` whose error becomes this variant (`cause`) of the
    // enclosing function's error enum; -1 = the error passes through unchanged.
    int m_Wrap = -1;
    InternedString m_LinkName;
    // Packed boolean flags (contiguous to eliminate padding holes).
    // L7.8: move synthetic node created for an inferred body-move closure
    // capture.
    bool m_InferredCapture = false;
    // L-OWN.8: implicit method receiver borrow (`&`/`&mut`) inserted by
    // checker::receiver().
    bool m_Autoref = false;
    bool m_BorrowCarried = false; // DF.3b slice 8 (D770): Function::borrow_carried
    bool m_IsPlace = false, m_MutablePlace = false;
    // SO.2 slice 2: a written `x as T` at a call argument / `return` that expects
    // T where x already is T or widens to it (D935); `agni check --lint` reports
    // it (W0921).
    bool m_RedundantCast = false;
    // Edition 3 (§2.4): set when `::` was written for a type-level member path
    // (`Player::spawn`, `Direction::north`, `T::Item`, `u32::from_le_bytes`, `T::get(&t)`).
    bool m_TypeLevelPath = false;
    bool m_UnionMember = false; // H3.1b3: Member of a `c union` (a borrow takes the whole union)
    bool m_Terminates = false;
    bool m_StatementMatch = false;
    // R4c c7 slice 4 (D736): a call whose arguments after the first are evaluated
    // before the first: `a.index_mut(i)` (the index before the `&mut a` receiver
    // borrow, a two-phase borrow in effect) and the operator call of `a[i] op= v`
    // (the right side before the place).
    bool m_OperandsFirst = false;
    // R5.6a (D838): a call to a sealed fresh-loan fn (Function::fresh_loan).
    bool m_FreshLoan = false;
    // R4-5 slice 3c (D1034): a call to the sealed `ArenaList.get`
    // (Function::carried_view).
    bool m_CarriedView = false;
    bool m_StoreResult = false;
    // Checked Fn(T, .., T): T consuming only moves of the same opaque ref T.
    // An instance no longer has that bound or type parameter to inspect.
    bool m_MovesOpaqueInputs = false;
    // R8.3 (history.md#concurrency S1-S2): a call to the shipped
    // `thread::Scope.start` (Function::scoped_spawn): its closure's loans must be
    // the scope body's inputs and stay live until the body ends.
    bool m_ScopedSpawn = false;
    // Binary `+` built from `$"..."` (history.md#string-format F0): folded or
    // refused per D600 / D607.
    bool m_Interpolation = false;
    // R5.9a: a hole the handler lowering already checked before placing it in a
    // step call; the step's own check takes it as is.
    bool m_Prechecked = false;
    bool m_ResultConstructor = false;
    // The checker folded a `memory::size_of` / `align_of` / `offset_of` query
    // here (the LSP hovers its value; an offset_of becomes a plain Integer, so
    // the kind alone cannot tell).
    bool m_LayoutQuery = false;
    // L4 (history.md#core-ergonomics section 4): a `@build::embed` /
    // `@build::embed_text` literal whose file the loader has not read yet; `text`
    // holds the written path until then.
    bool m_EmbedPending = false;
    // Edition 3 (§5.3): unresolved contextual type-level call (`.zero()`, `.create(100)`).
    bool m_ContextualCall = false;
    // Edition 3 (§5.1): value expression synthesized from `{ x }` field shorthand.
    bool m_FieldShorthand = false;
    // Edition 3 (§5.10): count of trailing default arguments expanded at this direct call site.
    uint8_t m_SynthesizedDefaults = 0;
};
using E = AstPtr<Expr>;

struct Stmt
{
    enum class Kind : uint8_t
    {
        Block,
        Binding,
        Expression,
        Assign,
        If,
        IfLet,
        While,
        For,
        Return,
        Break,
        Continue,
        Defer,
        Match,
        Discard,
        ConstFor
    };
    Kind m_Kind{};
    bool m_MutableBinding = false;
    // R4c c7 slice 4 (D736): an assignment whose place holds an `a.index_mut(i)`
    // call: the right side is evaluated before the place (Rust's order for `a[i]
    // = v`), so the `&mut a` loan starts only after the operands are computed and
    // `b[0] = b[1]` borrow-checks.
    bool m_ValueFirst = false;
    // `unsafe { ... }` (R2 step 5, D556): a Block whose statements may perform
    // unsafe operations.
    bool m_UnsafeBlock = false;
    // L8 (D-C221): a Match statement the parser built from `if let PATTERN = v {
    // } else { }`; the formatter lays it out as the `if` statement it was written
    // as.
    bool m_IfLetPattern = false;
    // L1: the Block a range `for` became (parser range_for): its second hidden
    // binding takes the first one's type, so `0..n` counts in n's type.
    bool m_RangeFor = false;
    // L1 slice 2: the Block a `for (x in xs)` became (view form); `for_exclusive`
    // = written
    // `&mut xs`. The checker swaps in the Iterator protocol form for a non-view
    // iterable.
    bool m_ForIn = false;
    bool m_ForExclusive = false;
    bool m_ForEnumerate = false;
    // R4-4: the statements a destructuring `let` became after its hidden binding
    // (one field binding per listed field, then the end marker: a Discard naming
    // the hidden binding that drops the rest fields and never runs the
    // destructor).
    bool m_DestructurePart = false;
    bool m_DestructureEnd = false;
    bool m_ConsumeSelf = false;
    // L10.6b: `async let name = expr;` structured child operation pinned in the
    // parent frame.
    bool m_AsyncLet = false;
    int m_Symbol = -1;
    // L5: a labeled `break` / `continue`: the index of its target loop in the
    // enclosing-loop stack (0 = outermost loop of the function); -1 = the
    // innermost loop.
    int m_LoopDepth = -1;
    Span m_Span;
    InternedString m_Name;
    CompactString m_Op;
    // L5 (history.md#core-ergonomics section 5): `outer: while (...)` names its
    // loop; `break outer;` / `continue outer;` name their target. The checker
    // resolves a named jump to `loop_depth`.
    CompactString m_Label;
    // R4-4: `let T { a, b: x, .. } = v;` is the hidden binding `let $dN = v;`
    // carrying the written pattern, then `let a = move $dN.a; let x = move
    // $dN.b;` and the end marker.
    struct Destructure
    {
        Type m_Type;
        std::vector<std::string> m_Fields, m_Names;
        std::vector<Span> m_Spans;
        std::vector<size_t> m_Indices;
        size_t m_Arity = 0;
        bool m_Rest = false;
        bool m_Tuple = false;
        bool m_AllowRef = false;
    };
    std::shared_ptr<const Destructure> m_Destructure;
    // UA.2 / UA.5 / M3: `const for [<F: Bounds>] (f in meta::fields<T>() |
    // meta::variants<E>() | v.fields() | meta::methods<T>() | m.match_fn*<...>())
    // { body }`.
    struct ConstForInfo
    {
        enum class Kind : uint8_t
        {
            Fields,
            Variants,
            VariantFields,
            Methods,
            MethodSig
        };
        Kind m_Kind = Kind::Fields;
        std::string m_VarName;
        Span m_VarSpan;
        std::string m_ParamName;
        std::vector<GenericParam> m_Bounds;
        std::vector<Type> m_PrefixTypes;
        Type m_TargetType;
        Type m_FieldType;
        int m_ParentVariantSymbol = -1;
    };
    std::shared_ptr<ConstForInfo> m_ConstFor;
    OptionalType m_Annotation;
    Type m_Type;
    E m_Expr, m_Condition, m_Place;
    std::vector<AstPtr<Stmt>> m_Statements;
    AstPtr<Stmt> m_Body, m_Otherwise, m_Init, m_Increment;
};
using S = AstPtr<Stmt>;
// L8 (D-C220): value pattern range (inclusive or half-open).
struct MatchValuePattern
{
    E m_Low, m_High;
    Span m_Span;
    bool m_Exclusive = false;
    [[nodiscard]]
    auto Last() const -> Wide
    {
        return m_High ? Wide(*m_High->m_Constant) - (m_Exclusive ? 1 : 0) : Wide(*m_Low->m_Constant);
    }
};
// L2.2c: recursive tuple/struct/literal/bool pattern tree inside a `match` /
// `if let` arm. Variant (tuple-variant fix): `.v` / `.v { f: p, g }` / `ok(p)`
// / `err(p)` as a sub-pattern; `name` = the variant as written (`.v`, or `ok` /
// `err` without a dot = the positional result form); `entries` = the payload
// fields (`payload` for `ok` / `err`).
struct MatchPattern
{
    enum class Kind
    {
        Wildcard,
        Binding,
        Tuple,
        Struct,
        Value,
        Bool,
        Variant
    };
    Kind m_Kind = Kind::Wildcard;
    Span m_Span;
    std::string m_Name;
    OptionalType m_StructType;
    struct Entry
    {
        std::string m_Key;
        Span m_Span;
        std::shared_ptr<MatchPattern> m_Sub;
    };
    std::vector<Entry> m_Entries;
    std::vector<MatchValuePattern> m_Values;
    bool m_BoolVal = false;
    size_t m_Arity = 0;
    bool m_Rest = false;
};
struct MatchArm
{
    Span m_Span;
    std::string m_Variant;
    std::vector<std::string> m_Fields, m_Bindings;
    std::vector<size_t> m_FieldIndices;
    std::vector<int> m_Symbols;
    std::vector<Type> m_Types;
    size_t m_VariantIndex = 0;
    bool m_Wildcard = false, m_Terminates = false;
    bool m_Positional = false;
    bool m_IsStructPattern = false;
    uint32_t m_OrGroup = 0;
    struct PatternAlternative
    {
        Span m_Span;
        std::string m_Variant;
        std::vector<std::string> m_Fields, m_Bindings;
        std::vector<std::shared_ptr<MatchPattern>> m_PayloadPatterns;
        bool m_Positional = false;
    };
    std::vector<PatternAlternative> m_Alternatives;
    // Integer / char arm (R2.2): `low` alone = literal, `low..=high` = inclusive
    // range; several = an or-pattern. The checker folds both bounds into
    // `constant`. No bindings. L8 (D-C220): `low..high` is half-open
    // (`exclusive`); `last()` is the inclusive last matched value, so
    // exhaustiveness, overlap and lowering see an inclusive interval. The AST
    // keeps the written bound (no fold into `high->constant`), so a re-check of a
    // cloned instance is exact.
    using ValuePattern = MatchValuePattern;
    std::vector<ValuePattern> m_Values;
    std::shared_ptr<MatchPattern> m_Pattern;
    std::vector<std::shared_ptr<MatchPattern>> m_PayloadPatterns;
    std::vector<std::vector<size_t>> m_FieldPaths;
    struct FieldTest
    {
        struct Range
        {
            Wide m_Low = 0;
            Wide m_High = 0;
        };
        std::vector<size_t> m_Path;
        std::vector<Range> m_Ranges;
        Type m_Type;
        bool m_IsBool = false;
        bool m_BoolVal = false;
        Span m_Span;
        // A nested variant pattern: the enum at `path` holds variant `tag`.
        bool m_IsTag = false;
        size_t m_Tag = 0;
    };
    // A path step `match_variant_step | v` followed by `i` = payload field `i` of
    // variant `v` of the enum reached so far (a variant sub-pattern inside a
    // tuple / struct / payload).
    static constexpr size_t k_MatchVariantStep = size_t{1} << (sizeof(size_t) * 8 - 1);
    std::vector<FieldTest> m_FieldTests;
    std::vector<std::pair<std::vector<size_t>, Type>> m_DropPaths;
    // L8 (D649): `pattern if cond =>`; evaluated after the bindings, never counts
    // for exhaustiveness; a false guard re-dispatches to the later arms. No moves
    // (E0313).
    E m_Guard;
    E m_Expr;
    S m_Body;
    // H5.4b: a gated arm (selection removes it when inactive); one naming a gated
    // variant repeats that variant's conditions (E0122, D-H5.11).
    std::vector<TargetPredicate> m_TargetConditions = {};
};

} // namespace Agni
