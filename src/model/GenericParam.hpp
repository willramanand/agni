#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "model/Type.hpp"
#include "source/Span.hpp"

namespace Agni
{

// `<T: A + B, const N: usize>` on a fn / struct / enum / alias (R4c c1, D114):
// parsed and kept for the formatter / tools. R4c c3: free generic fns check
// once (D115); other generic declarations stay E0901 until c5 / c6.
struct Interface;
struct Unit;
struct Function;
// The first field that makes a generic function require a value for this slot.
// Forwarding functions share the witness. Only its presence affects callers'
// keys.
struct ValueRequirement
{
    // Encoded as one byte in the std snapshot.
    enum class Kind : uint8_t
    {
        Field,
        TypeArgument,
        FunctionParameter,
        TupleElement,
        ResultError,
        ArrayElement,
        OptionalPayload,
        ReferencePayload,
        OwnerPayload
    };
    Unit* m_Unit = nullptr;
    Span m_Span;
    Kind m_Kind = Kind::Field;
};
// A terminal member must store no result. A forwarding member must
// satisfy the named function parameter's own requirements instead.
struct ResultMember
{
    std::string m_Name;
    const Function* m_Target = nullptr;
    size_t m_Parameter = 0;
    // A call on Wrap<I.Inner> passes the specialized wrapper to the
    // target, which may define different associated types than I.Inner.
    OptionalType m_Wrapper = {};
    auto operator==(const ResultMember&) const -> bool = default;
};
struct GenericParam
{
    std::string m_Name;
    Span m_Span;
    std::vector<std::string> m_Bounds; // interface paths, `+`-joined in source
    OptionalType m_ConstType;          // set for `const N: T`
    bool m_Linear = false;             // D-C216: the `<linear T>` prefix
    bool m_Ref = false;                // DF.3a (D122): the `<ref T>` prefix (borrowed args)
    OptionalType m_DefaultType;        // R4c c7: `<Rhs = Self>` (interface params only)
    // Checker (c3): the opaque Type::Form::Parameter type, and each bound's interface +
    // its unit.
    Type m_Type = {};
    std::vector<std::pair<Unit*, const Interface*>> m_Interfaces = {};
    // c3 slice 2 (D458): the builtin marker bounds `Copy` / `Linear`.
    bool m_CopyBound = false, m_LinearBound = false;
    // H2.3b (D575): the builtin marker bound `Plain` (spec section 15 Raw memory
    // rule 7).
    bool m_PlainBound = false;
    // H4.1: the builtin marker bounds `Share` / `Transfer` (spec 12 rule 7),
    // structural.
    bool m_ShareBound = false, m_TransferBound = false, m_ReloadSafeBound = false;
    // UA.2: `std::meta::Record` builtin marker bound (all user `struct` and `c
    // struct` types).
    bool m_RecordBound = false;
    // UA.5: `std::meta::Enum` builtin marker bound (all user `enum` types).
    bool m_EnumBound = false;
    // LC5: `NoDrop` (`!needs_cleanup()`) and `Owned` (`!contains_borrow() &&
    // !ref_struct()`).
    bool m_NoDropBound = false, m_OwnedBound = false;
    // c7 slice 5 (D737): a bound's written interface args (`T: ops::Mul<f32>`),
    // parallel to `bounds` (null = none written); the checker's resolved ones
    // parallel `interfaces` (leading written args only; the rest take the
    // interface defaults, `Self` = the type).
    std::vector<std::shared_ptr<const TypeArguments>> m_BoundArgs = {};
    std::vector<std::vector<Type>> m_InterfaceArgs = {};
    // R4d d3 slice 2 (D747): `F: Fn(A): R` / `FnMut(A): R` = the written
    // signature as a `fn(A): R` type (parser), resolved into `fn_signature` by
    // the checker. A call `f(a)` on `f: F` checks against it; each instance calls
    // the closure type's fn directly.
    OptionalType m_FnBound = {};
    OptionalType m_FnSignature = {};
    bool m_FnBoundMutable = false;
    // R4d d4 slice 2 (D752): `F: FnOnce(A): R`: `f(a)` passes `move f` (one
    // call).
    bool m_FnBoundOnce = false;
    // L10.10 (LD-037): `F: Fn(A): R from self` / `FnMut(A): R from self`:
    // returned borrow or operation borrows the callable (`args[0]`).
    bool m_FnBoundLending = false;
    // Inferred by ownership checking for a generic function. The body can
    // abandon a value of this parameter without handling its results.
    bool m_RequiresResultFree = false;
    // Substitution must keep the referent of a returned shared record free of
    // mutable loans.
    bool m_RequiresSharedBorrows = false;
    std::shared_ptr<ValueRequirement> m_RequiresValue = {};
    // A projection such as I.Item can carry a result independently of I.
    // Store only inferred requirements, including unbounded associated types.
    std::vector<ResultMember> m_ResultMembers = {};
    // R4-2 (D1013): a function parameter `T: I` gets one parameter `T.Name` per
    // bounded associated type of its bounds (type = the projection leaf,
    // interfaces = Name's bounds); scope lookups of a projection find it here.
    // One level (never a projection's own).
    std::vector<GenericParam> m_Projections = {};
};

} // namespace Agni
