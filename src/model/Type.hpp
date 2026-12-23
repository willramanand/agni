#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "abi/CallingConvention.hpp"
#include "language/Capabilities.hpp"
#include "language/LangItems.hpp"
#include "model/Traits.hpp"
#include "model/TypeName.hpp"
#include "source/Span.hpp"

namespace Agni
{

struct Expr;

struct TypeArgument;
struct Type;
// The recursive facts of one composite type (contains_result / _linear /
// _borrow), memoized per distinct type while check_borrows runs
// (borrow/replay.cc, TypeFlagsScope): the borrow checker asks them of every
// value's type, and a deep alias chain (`type A4000 = A3999[1]`) would cost its
// depth per question, D x U over U uses. Null outside that scope and for a type
// holding a type parameter (the same spelling names other parameters in other
// bodies).
struct TypeFlags
{
    Caps m_Caps;
};
struct TypeFlagsMemo;
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables) -- Public thread-local borrow-run memo hook.
extern thread_local TypeFlagsMemo* g_ActiveTypeFlags;
auto MemoizedTypeFlags(const Type& type) -> const TypeFlags*;
// This thread's memo for check_borrows run `run` (emptied when the run
// changes).
auto TypeFlagsForRun(uint64_t run) -> TypeFlagsMemo*;
auto TypeFlagsRun(const TypeFlagsMemo& memo) -> uint64_t;
struct Type
{
    enum class Form : uint8_t
    {
#define AGNI_CAPABILITY(name, storage, leaf) name,
#include "language/capabilities.inc"
#undef AGNI_CAPABILITY
    };
    Form m_Form = Form::Named;
    // R4c c5 slice 5: the parser's `Self` substitution in an impl method (written
    // `Self`, not the target's name): only these become the parametric
    // `Holder<T>` of a generic target.
    bool m_SelfSpelled = false;
    bool m_ShareQualified = false;
    // Stable declaration identity for opaque parameters. Keep name bare for
    // substitution.
    CompactString m_ParameterScope;
    // Array length; `unsized` marks the internal `T[]` referent of a `Slice<T>`
    // view.
    static constexpr uint64_t k_Unsized = UINT64_MAX;
    TypeName m_Name = TypeName::VoidName();
    uint64_t m_Length = 0;
    // Unresolved array length spelling (display only) from the parser.
    CompactString m_LengthText;
    // Type alias spelling of this (top-level) type, display only; identity is
    // `name`.
    CompactString m_Spelling;
    // Unresolved array length: a constant expression folded during type
    // resolution.
    std::shared_ptr<const Expr> m_LengthExpr;
    std::shared_ptr<const Type> m_Element;
    std::shared_ptr<const Type> m_Error;
    std::shared_ptr<TypeTraits> m_Traits;
    // R4c c1 (D114): `Name<A, B>` type arguments as parsed; the checker refuses
    // them (E0901) until generics are checked, so no resolved type carries them.
    std::shared_ptr<const std::vector<TypeArgument>> m_Args;
    // R4d d2: a FnPointer's parameter types (null for every other form).
    std::shared_ptr<const std::vector<Type>> m_Params;
    Type() = default;
    // NOLINTNEXTLINE(google-explicit-constructor) -- Intentional implicit type construction from TypeName.
    Type(TypeName name) : m_Name(std::move(name))
    {
    }
    Type(const Type&) = default;
    Type(Type&&) noexcept = default;
    auto operator=(Type value) noexcept -> Type&
    {
        std::swap(m_Form, value.m_Form);
        std::swap(m_SelfSpelled, value.m_SelfSpelled);
        std::swap(m_ShareQualified, value.m_ShareQualified);
        m_ParameterScope.Swap(value.m_ParameterScope);
        m_Name.Swap(value.m_Name);
        std::swap(m_Length, value.m_Length);
        m_LengthText.Swap(value.m_LengthText);
        m_Spelling.Swap(value.m_Spelling);
        m_LengthExpr.swap(value.m_LengthExpr);
        m_Element.swap(value.m_Element);
        m_Error.swap(value.m_Error);
        m_Traits.swap(value.m_Traits);
        m_Args.swap(value.m_Args);
        m_Params.swap(value.m_Params);
        return *this;
    }
    // R4d d2: `fn(params): result` (not interned: equality is by the spelled
    // name). R6a.7: `c_abi` = `extern C fn(params): result`, called with the C
    // convention (the name starts with "extern C ", so a C and a native pointer
    // of one signature differ). H9.1a (D-C78): `variadic` = `extern C fn(A, ...)`
    // (C only), spelled with a `...` row. H6.1: `abi` names the convention
    // (`extern win64 fn(..)`); pointers of two ABIs differ.
    static auto FunctionPointer(std::vector<Type> params, Type result, bool cAbi = false, bool variadic = false,
                                Agni::Abi abi = Agni::Abi::C) -> Type;
    // L2.1 (D633): parsed `(A, B, ...)` tuple type (2+ elements).
    static auto Tuple(std::vector<Type> elements) -> Type;
    [[nodiscard]]
    auto IsTupleType() const -> bool
    {
        return (m_Form == Form::Named || m_Form == Form::Tuple) && m_Params != nullptr;
    }
    // R4d d3 slice 3: the `Fn(params): result` interface leaf (`kind` = Fn /
    // FnMut / FnOnce).
    static auto FnInterfaceType(const std::string& kind, std::vector<Type> params, Type result, bool transfer = false)
        -> Type;
    // RF2.d.2 (F-035): a `fn(..)` pointer or `Fn(..)` interface leaf with each
    // parameter and the result mapped by `map` (the name re-spelled); any other
    // type unchanged.
    auto MapSignature(const std::function<Type(const Type&)>& map) const -> Type;
    // RF2.d.2 (F-035): a signature leaf (`fn(..)` / `Fn(..)`) whose parameter
    // types matter.
    [[nodiscard]]
    auto SignatureLeaf() const -> bool
    {
        return m_Params && (m_Form == Form::FnPointer || m_Form == Form::Interface);
    }
    [[nodiscard]]
    auto FnPointer() const -> bool
    {
        return m_Form == Form::FnPointer;
    }
    [[nodiscard]]
    auto CFnPointer() const -> bool
    {
        return m_Form == Form::FnPointer && m_Name.Str().starts_with("extern ");
    }
    // H6.1: the convention of an `extern <abi> fn(..)` pointer (C for any other
    // type).
    [[nodiscard]]
    auto FnAbi() const -> Agni::Abi;
    // H9.1a (D-C78): an `extern C fn(A, ...)` pointer: its own parameter list
    // ends in `...`.
    [[nodiscard]]
    auto CVariadic() const -> bool;
    // H4.2c (D889): `T*?` / `(const T*)?` / `(extern C fn ..)?` is one pointer
    // word with a null niche (None = null; a `T*` / C code pointer is never null
    // by type), as C stores it.
    [[nodiscard]]
    auto NullNiche() const -> bool
    {
        return m_Form == Form::Optional && m_Element &&
               (m_Element->m_Form == Form::Pointer || m_Element->m_Form == Form::ConstPointer ||
                m_Element->CFnPointer());
    }
    // Composite builders. Without an unresolved length spelling they are interned
    // per thread by the identity of the parts' names (see
    // interned_type_name_bytes): the same parts return the same shared Type.
    static auto Compose(Form form, Type element) -> Type;
    static auto Array(Type element, uint64_t length, std::string_view lengthText = {}) -> Type;
    static auto Result(Type value, Type error) -> Type;
    static auto MakeComposite(Form form, Type element) -> Type;
    static auto MakeArray(Type element, uint64_t length, std::string_view lengthText) -> Type;
    static auto MakeResult(Type value, Type error) -> Type;
    // Whether a value of this type carries result obligations. A reference does
    // not: the obligation stays with the owner of the referent (R4a.7, D148).
    [[nodiscard]]
    auto ContainsResult() const -> bool
    {
        return Caps().m_Results;
    }
    // DF.4a (spec 9 Linear): whether a value of this type holds a linear value (a
    // must-consume obligation that only a move ends). References and pointers
    // never own their referent.
    [[nodiscard]]
    auto ContainsLinear() const -> bool
    {
        return Caps().m_Linear;
    }
    // D1092: cleanup may release a linear value. An erased callback can
    // capture a suspended frame even when the signature reveals no owner.
    [[nodiscard]]
    auto ContainsReleasedLinear() const -> bool
    {
        return Caps().m_ReleasedLinear;
    }
    // The borrow checker's obligation positions: results (E0301) and linear
    // values (E0208).
    [[nodiscard]]
    auto ContainsObligation() const -> bool
    {
        const auto k_C = Caps();
        return k_C.m_Results || k_C.m_Linear;
    }
    // GE.1b: whether a value of this type holds an InteriorMut (mutable behind
    // `&`), so its storage may change while only shared borrows exist: never
    // `readonly` / `noalias`. A reference or raw pointer does not (its own slot
    // is not written through it).
    [[nodiscard]]
    auto ContainsInteriorMut() const -> bool
    {
        return Caps().m_Interior;
    }
    [[nodiscard]]
    auto Reference() const -> bool
    {
        return m_Form == Form::SharedReference || m_Form == Form::MutableReference;
    }
    [[nodiscard]]
    auto Pointer() const -> bool
    {
        return m_Form == Form::Pointer || m_Form == Form::ConstPointer;
    }
    // R4d d1: `&I` / `&mut I`, a fat `{data, vtable}` borrow (dynamic dispatch).
    [[nodiscard]]
    auto InterfaceReference() const -> bool
    {
        return Reference() && m_Element && m_Element->m_Form == Form::Interface;
    }
    [[nodiscard]]
    auto ShareQualifiedInterfaceRef() const -> bool
    {
        return m_Form == Form::SharedReference && m_Element && m_Element->m_Form == Form::Interface &&
               !m_Element->FnInterface() && m_Element->m_ShareQualified;
    }
    [[nodiscard]]
    auto InterfaceRefMeetsMarker(bool isShare, bool isTransfer) const -> bool
    {
        if (!m_Element || m_Element->m_Form != Type::Form::Interface)
        {
            return false;
        }
        if (m_Form == Form::SharedReference)
        {
            return (isShare || isTransfer) && ShareQualifiedInterfaceRef();
        }
        if (m_Form == Form::MutableReference)
        {
            return isTransfer && m_Element->FnInterfaceTransfer();
        }
        return false;
    }
    // R4d d3 slice 3 (D748): the referent of `&Fn(A): R` / `&mut FnMut(A): R`, an
    // Interface leaf carrying the signature like a FnPointer (`params`, `element`
    // = result); `name` spells `Fn(..)` / `FnMut(..)` / `FnOnce(..)`. Its vtable
    // has one call slot.
    [[nodiscard]]
    auto FnInterface() const -> bool
    {
        return m_Form == Form::Interface && m_Params != nullptr;
    }
    [[nodiscard]]
    auto FnInterfaceMutable() const -> bool
    {
        return FnInterface() && m_Name.Str().starts_with("FnMut(");
    }
    [[nodiscard]]
    auto FnInterfaceOnce() const -> bool
    {
        return FnInterface() && m_Name.Str().starts_with("FnOnce(");
    }
    [[nodiscard]]
    auto FnInterfaceTransfer() const -> bool
    {
        return FnInterface() && m_Name.Str().ends_with("+Transfer");
    }
    // R4d d4 slice 3 (D753): `own Fn(A): R` (FnMut / FnOnce), an owned fat {env,
    // vtable}; the only Owner that is not one thin pointer.
    [[nodiscard]]
    auto OwnedClosure() const -> bool
    {
        return m_Form == Form::Owner && m_Element && m_Element->FnInterface();
    }
    [[nodiscard]]
    auto ContainsBorrow() const -> bool
    {
        return Caps().m_Borrows;
    }
    // DF.3b K20 (D763): dropping the value may run a destructor that reads the
    // loans it holds: an own `drop fn`, or a field whose drop does (`loan_drop`);
    // an owned field without one cannot reach the loans. A generic body is
    // checked once for all instances, so a non-Copy type parameter (`ref T`) or a
    // generic struct over one counts as reading (conservative there only).
    [[nodiscard]]
    auto DropReadsLoans() const -> bool
    {
        return Caps().m_LoanDrop;
    }
    // R4b b6: a `ref struct` value (borrowed fields; storage limited, spec 6).
    // DF.3a (D122): a `<ref T>` parameter's value counts as one too (an opaque
    // loan set, same storage sites).
    [[nodiscard]]
    auto RefStruct() const -> bool
    {
        return (m_Form == Form::Named || m_Form == Form::Parameter) && m_Traits && m_Traits->m_Borrows;
    }
    // DF.3a (D122): a `<ref T>` parameter's value; its loans have no field
    // structure.
    [[nodiscard]]
    auto BorrowParameter() const -> bool
    {
        return m_Form == Form::Parameter && m_Traits && m_Traits->m_Borrows;
    }
    [[nodiscard]]
    auto ContainsRefStruct() const -> bool
    {
        return RefStruct() || (!Pointer() && !FnPointer() && m_Element &&
                               (m_Element->ContainsRefStruct() || (m_Error && m_Error->ContainsRefStruct())));
    }
    [[nodiscard]]
    auto ContainsMutableBorrow() const -> bool
    {
        return Caps().m_MutableBorrows;
    }
    [[nodiscard]]
    auto Slice() const -> bool
    {
        // Any view: Slice<T> (shared) or SliceMut<T> (mutable) reference to an
        // unsized array.
        return Reference() && m_Element->m_Form == Form::Array && m_Element->m_Length == k_Unsized;
    }
    [[nodiscard]]
    auto Caps() const -> Caps
    {
        if (m_Element && g_ActiveTypeFlags)
        {
            if (const auto* flags = MemoizedTypeFlags(*this))
            {
                return flags->m_Caps;
            }
        }
        return Caps::Of(*this);
    }
    // Seed the unrequested bit at its final value to keep single-property
    // queries short-circuiting independently across Result arms.
    [[nodiscard]]
    auto Copyable() const -> bool
    {
        struct Caps value{true, true};
        value.Include(*this);
        return value.m_Copyable;
    }
    [[nodiscard]]
    auto NeedsCleanup() const -> bool
    {
        struct Caps value{false, false};
        value.Include(*this);
        return value.m_Cleanup;
    }
    [[nodiscard]]
    auto Bits() const -> int;
    [[nodiscard]]
    auto Floating() const -> bool
    {
        return m_Name == "f32" || m_Name == "f64" || m_Name == "f16" || m_Name == "bf16";
    }
    // H7.2: `f16` / `bf16`, stored as IR half / bfloat, computed in f32 per
    // operation.
    [[nodiscard]]
    auto Half() const -> bool
    {
        return m_Name == "f16" || m_Name == "bf16";
    }
    // H7.3 (history.md#simd): `Simd<T, N>` (alias `TxN`), a compiler-known Named
    // leaf spelled "Simd<T, N>" with `element` = the lane type and `length` = N;
    // IR `<N x T>`.
    static auto SimdOf(const Type& lane, uint64_t lanes) -> Type;
    [[nodiscard]]
    auto Simd() const -> bool
    {
        return m_Form == Form::Named && m_Element && m_Name.Str().starts_with("Simd<");
    }
    // `char`: a Unicode scalar value held as u32 (R2 step 1); compares only, no
    // arithmetic (D534).
    [[nodiscard]]
    auto Character() const -> bool
    {
        return m_Form == Form::Named && m_Name == "char";
    }
    // `std::string::StringView` (R2 step 3; D780 lang item): `pub ref struct
    // StringView { data: Slice<u8> }` (D781) in the leaf `std::string::view`,
    // marked
    // `@runtime::lang_item("StringView")`. The compiler names it as a text
    // literal's type; its loans follow the generic ref struct rules.
    // `string_view_path` is the spelling users import
    // (`std::string::StringView`).
    static constexpr const char* k_StringViewPath = "std.string.StringView";
    [[nodiscard]]
    auto LiteralRole() const -> LiteralRole
    {
        return m_Form == Form::Named && m_Traits ? m_Traits->m_Literal : LiteralRole::None;
    }
    [[nodiscard]]
    auto StringView() const -> bool
    {
        return LiteralRole() == LiteralRole::Text;
    }
    // R6a.9f (D-C262): `c"..."` is a `std::ffi::CStr` (NUL-terminated bytes,
    // `.ptr(): const c_char*`) and `w"..."` a `std::ffi::WStr` (NUL-terminated
    // UTF-16 units, `.ptr(): const u16*`). SA.5 (D785): lang item ref structs `{
    // data: Slice<u8> / Slice<u16> }` (len without the NUL) in the leaf
    // std::ffi::cstr, like StringView; their accessors are std source. `*_path`
    // is the spelling users import (`std::ffi::CStr`).
    static constexpr const char* k_CstrPath = "std.ffi.CStr";
    static constexpr const char* k_WstrPath = "std.ffi.WStr";
    [[nodiscard]]
    auto CString() const -> bool
    {
        return LiteralRole() == LiteralRole::CText || LiteralRole() == LiteralRole::WText;
    }
    [[nodiscard]]
    auto Integer() const -> bool
    {
        return Bits() != 0 && m_Name != "bool" && !Floating() && !Character();
    }
    [[nodiscard]]
    auto Numeric() const -> bool
    {
        return Integer() || Floating();
    }
    [[nodiscard]]
    auto SignedInt() const -> bool
    {
        return Integer() && m_Name[0] == 'i';
    }
    auto operator==(const Type& other) const -> bool
    {
        return m_Form == other.m_Form && m_ShareQualified == other.m_ShareQualified &&
               (m_Form == Form::Named || m_Form == Form::Parameter || m_Form == Form::Interface ||
                        m_Form == Form::FnPointer
                    ? m_Name == other.m_Name
                    // Shared children (interned resolved types) compare by
                    // identity, so a doubling alias chain is not walked as a tree.
                    : (m_Element == other.m_Element || *m_Element == *other.m_Element) &&
                          (m_Form != Form::Result || m_Error == other.m_Error || *m_Error == *other.m_Error) &&
                          (m_Form != Form::Array ||
                           (!m_LengthExpr && !other.m_LengthExpr
                                ? m_Length == other.m_Length
                                : m_LengthExpr && other.m_LengthExpr && m_LengthText == other.m_LengthText)));
    }
};
inline constexpr std::array k_StorageRules{
#define AGNI_CAPABILITY(name, storage, leaf) StorageRule::storage,
#include "language/capabilities.inc"
#undef AGNI_CAPABILITY
};
static_assert(k_StorageRules.size() == static_cast<size_t>(Type::Form::Tuple) + 1);
inline constexpr auto StorageRule(Type::Form form) -> StorageRule
{
    return k_StorageRules[static_cast<size_t>(form)];
}

inline constexpr std::array k_CapLeafRules{
#define AGNI_CAPABILITY(name, storage, leaf) CapLeafRule::leaf,
#include "language/capabilities.inc"
#undef AGNI_CAPABILITY
};
static_assert(k_CapLeafRules.size() == static_cast<size_t>(Type::Form::Tuple) + 1);
inline constexpr auto CapLeafRule(Type::Form form) -> CapLeafRule
{
    return k_CapLeafRules[static_cast<size_t>(form)];
}

inline void Caps::Include(const Type& field)
{
    // Only follow stored parts. In particular, recursive owners terminate
    // here, and equal parameter spellings may have different bounds.
    const Type* part = &field;
    while (m_Copyable || !m_Cleanup)
    {
        switch (StorageRule(part->m_Form))
        {
        case StorageRule::Nominal:
            if (part->m_Traits)
            {
                m_Copyable = m_Copyable && part->m_Traits->m_Copyable;
                m_Cleanup = m_Cleanup || part->m_Traits->m_Cleanup;
            }
            return;
        case StorageRule::Parameter:
            m_Copyable = m_Copyable && part->m_Traits && part->m_Traits->m_Copyable;
            return;
        case StorageRule::Copy:
            return;
        case StorageRule::Exclusive:
            m_Copyable = false;
            return;
        case StorageRule::Owner:
            m_Copyable = false;
            m_Cleanup = true;
            return;
        case StorageRule::Element:
            part = part->m_Element.get();
            break;
        case StorageRule::Both:
            Include(*part->m_Element);
            part = part->m_Error.get();
            break;
        }
    }
}

auto SimdNoPadding(const Type& simd) -> bool;

inline auto Caps::Combine(const Type& type, const Caps* elementCaps, const Caps* errorCaps) -> Caps
{
    Caps c;
    switch (CapLeafRule(type.m_Form))
    {
    case CapLeafRule::Nominal:
        if (type.m_Traits)
        {
            c.m_Copyable = type.m_Traits->m_Copyable;
            c.m_Cleanup = type.m_Traits->m_Cleanup;
            c.m_Results = type.m_Traits->m_Results;
            c.m_Linear = type.m_Traits->m_Linear;
            c.m_ReleasedLinear = type.m_Traits->m_ReleasedLinear;
            c.m_Interior = type.m_Traits->m_Interior;
            c.m_Borrows = type.m_Traits->m_Borrows;
            c.m_MutableBorrows = type.m_Traits->m_MutableBorrows;
            c.m_LoanDrop = type.m_Traits->m_Borrows &&
                           (type.m_Traits->m_Destructor || type.m_Traits->m_LoanDrop || type.m_Traits->m_Parametric);
            c.m_Share = type.m_Traits->m_Share;
            c.m_Transfer = type.m_Traits->m_Transfer;
            c.m_ReloadSafe = type.m_Traits->m_ReloadSafe;
            c.m_Plain = type.m_Traits->m_Plain;
            c.m_ZeroValid = type.m_Traits->m_ZeroValid;
        }
        else
        {
            const bool k_IntOrFloat = type.Integer() || type.Floating();
            const bool k_Simd = type.Simd();
            c.m_Plain = k_IntOrFloat || (k_Simd && SimdNoPadding(type));
            c.m_ZeroValid = k_IntOrFloat || k_Simd || type.m_Name == "bool" || type.m_Name == "char";
        }
        return c;
    case CapLeafRule::Parameter:
        if (type.m_Traits)
        {
            c.m_Copyable = type.m_Traits->m_Copyable;
            c.m_Linear = type.m_Traits->m_Linear;
            c.m_Borrows = type.m_Traits->m_Borrows;
            c.m_MutableBorrows = type.m_Traits->m_MutableBorrows;
            c.m_LoanDrop = type.m_Traits->m_Borrows && !type.m_Traits->m_Copyable;
            c.m_Share = type.m_Traits->m_Share;
            c.m_Transfer = type.m_Traits->m_Transfer;
            c.m_ReloadSafe = type.m_Traits->m_ReloadSafe;
            c.m_Plain = type.m_Traits->m_Plain;
        }
        else
        {
            c.m_Copyable = false;
            c.m_Share = false;
            c.m_Transfer = false;
            c.m_ReloadSafe = false;
        }
        return c;
    case CapLeafRule::RawPointer:
        c.m_Share = false;
        c.m_Transfer = false;
        c.m_ReloadSafe = false;
        c.m_NullableZeroValid = true;
        return c;
    case CapLeafRule::FnPointer:
        c.m_ReloadSafe = false;
        c.m_NullableZeroValid = type.CFnPointer();
        return c;
    case CapLeafRule::Interface:
        c.m_Share = false;
        c.m_Transfer = false;
        c.m_ReloadSafe = false;
        return c;
    case CapLeafRule::SharedRef:
    {
        const Caps k_Elem = elementCaps ? *elementCaps : Caps::Of(*type.m_Element);
        const bool k_Iface = type.m_Element && type.m_Element->m_Form == Type::Form::Interface;
        c.m_Borrows = true;
        // A shared handle is Copy, but its referent can still carry exclusive
        // loans.
        c.m_MutableBorrows = k_Elem.m_MutableBorrows;
        c.m_Share = (!k_Iface && k_Elem.m_Share) || type.InterfaceRefMeetsMarker(true, false);
        c.m_Transfer = (!k_Iface && k_Elem.m_Share) || type.InterfaceRefMeetsMarker(false, true);
        c.m_ReloadSafe = false;
        return c;
    }
    case CapLeafRule::MutRef:
    {
        const Caps k_Elem = elementCaps ? *elementCaps : Caps::Of(*type.m_Element);
        const bool k_Iface = type.m_Element && type.m_Element->m_Form == Type::Form::Interface;
        c.m_Copyable = false;
        c.m_Borrows = true;
        c.m_MutableBorrows = true;
        c.m_Share = !k_Iface && k_Elem.m_Share;
        c.m_Transfer = (!k_Iface && k_Elem.m_Transfer) || (type.m_Element && type.m_Element->FnInterfaceTransfer());
        c.m_ReloadSafe = false;
        return c;
    }
    case CapLeafRule::Owner:
    {
        const Caps k_Elem = elementCaps ? *elementCaps : Caps::Of(*type.m_Element);
        const bool k_Iface = type.m_Element && type.m_Element->m_Form == Type::Form::Interface;
        c.m_Copyable = false;
        c.m_Cleanup = true;
        c.m_Results = k_Elem.m_Results;
        c.m_Linear = k_Elem.m_Linear;
        c.m_ReleasedLinear = type.OwnedClosure() || k_Elem.m_ReleasedLinear;
        c.m_Interior = k_Elem.m_Interior;
        c.m_Borrows = k_Elem.m_Borrows;
        c.m_MutableBorrows = k_Elem.m_MutableBorrows;
        c.m_LoanDrop = k_Elem.m_LoanDrop;
        c.m_Share = !k_Iface && k_Elem.m_Share;
        c.m_Transfer = (!k_Iface && k_Elem.m_Transfer) || (type.m_Element && type.m_Element->FnInterfaceTransfer());
        c.m_ReloadSafe = !k_Iface && k_Elem.m_ReloadSafe;
        return c;
    }
    case CapLeafRule::Optional:
    {
        c = elementCaps ? *elementCaps : Caps::Of(*type.m_Element);
        c.m_Plain = false;
        c.m_ZeroValid = c.m_NullableZeroValid;
        c.m_NullableZeroValid = false;
        return c;
    }
    case CapLeafRule::Array:
    {
        c = elementCaps ? *elementCaps : Caps::Of(*type.m_Element);
        const bool k_Sized = type.m_Length != Type::k_Unsized;
        c.m_Plain = k_Sized && c.m_Plain;
        c.m_ZeroValid = k_Sized && c.m_ZeroValid;
        c.m_NullableZeroValid = false;
        return c;
    }
    case CapLeafRule::Result:
    {
        const Caps k_A = elementCaps ? *elementCaps : Caps::Of(*type.m_Element);
        const Caps k_B = errorCaps ? *errorCaps : Caps::Of(*type.m_Error);
        c.m_Copyable = k_A.m_Copyable && k_B.m_Copyable;
        c.m_Cleanup = k_A.m_Cleanup || k_B.m_Cleanup;
        c.m_Results = true;
        c.m_Linear = k_A.m_Linear || k_B.m_Linear;
        c.m_ReleasedLinear = k_A.m_ReleasedLinear || k_B.m_ReleasedLinear;
        c.m_Interior = k_A.m_Interior || k_B.m_Interior;
        c.m_Borrows = k_A.m_Borrows || k_B.m_Borrows;
        c.m_MutableBorrows = k_A.m_MutableBorrows || k_B.m_MutableBorrows;
        c.m_LoanDrop = k_A.m_LoanDrop || k_B.m_LoanDrop;
        c.m_Share = k_A.m_Share && k_B.m_Share;
        c.m_Transfer = k_A.m_Transfer && k_B.m_Transfer;
        c.m_ReloadSafe = k_A.m_ReloadSafe && k_B.m_ReloadSafe;
        return c;
    }
    case CapLeafRule::Tuple:
        if (type.m_Params)
        {
            for (const auto& p : *type.m_Params)
            {
                const Caps k_Pc = Caps::Of(p);
                c.m_Copyable = c.m_Copyable && k_Pc.m_Copyable;
                c.m_Cleanup = c.m_Cleanup || k_Pc.m_Cleanup;
                c.m_Results = c.m_Results || k_Pc.m_Results;
                c.m_Linear = c.m_Linear || k_Pc.m_Linear;
                c.m_ReleasedLinear = c.m_ReleasedLinear || k_Pc.m_ReleasedLinear;
                c.m_Interior = c.m_Interior || k_Pc.m_Interior;
                c.m_Borrows = c.m_Borrows || k_Pc.m_Borrows;
                c.m_MutableBorrows = c.m_MutableBorrows || k_Pc.m_MutableBorrows;
                c.m_Share = c.m_Share && k_Pc.m_Share;
                c.m_Transfer = c.m_Transfer && k_Pc.m_Transfer;
                c.m_ReloadSafe = c.m_ReloadSafe && k_Pc.m_ReloadSafe;
            }
        }
        return c;
    }
    return c;
}

inline auto Caps::Of(const Type& type) -> Caps
{
    const Caps* elemPtr = nullptr;
    const Caps* errPtr = nullptr;
    Caps elemVal;
    Caps errVal;
    if (type.m_Form != Type::Form::Named && type.m_Form != Type::Form::Parameter &&
        type.m_Form != Type::Form::Pointer && type.m_Form != Type::Form::ConstPointer &&
        type.m_Form != Type::Form::FnPointer && type.m_Form != Type::Form::Interface &&
        type.m_Form != Type::Form::Tuple)
    {
        if (type.m_Element)
        {
            elemVal = type.m_Element->Caps();
            elemPtr = &elemVal;
        }
        if (type.m_Form == Type::Form::Result && type.m_Error)
        {
            errVal = type.m_Error->Caps();
            errPtr = &errVal;
        }
    }
    return Caps::Combine(type, elemPtr, errPtr);
}

// 8-byte boxed optional<Type>: avoids embedding a full ~144-byte Type when
// absent (Stmt::annotation, Function::method_type / receiver_path /
// conformance_qualifier, GenericParam, etc.).
class OptionalType
{
    std::unique_ptr<Type> m_Ptr;

public:
    OptionalType() noexcept = default;
    // NOLINTNEXTLINE(google-explicit-constructor) -- Matches std::optional<Type> implicit construction.
    OptionalType(std::nullopt_t) noexcept
    {
    }
    // NOLINTNEXTLINE(google-explicit-constructor) -- Matches std::optional<Type> implicit construction.
    OptionalType(const Type& v) : m_Ptr(std::make_unique<Type>(v))
    {
    }
    // NOLINTNEXTLINE(google-explicit-constructor) -- Matches std::optional<Type> implicit construction.
    OptionalType(Type&& v) : m_Ptr(std::make_unique<Type>(std::move(v)))
    {
    }
    OptionalType(const OptionalType& o) : m_Ptr(o.m_Ptr ? std::make_unique<Type>(*o.m_Ptr) : nullptr)
    {
    }
    OptionalType(OptionalType&&) noexcept = default;
    // NOLINTNEXTLINE(google-explicit-constructor) -- Matches std::optional<Type> implicit conversion.
    OptionalType(const std::optional<Type>& o) : m_Ptr(o ? std::make_unique<Type>(*o) : nullptr)
    {
    }
    // NOLINTNEXTLINE(google-explicit-constructor) -- Matches std::optional<Type> implicit conversion.
    OptionalType(std::optional<Type>&& o) : m_Ptr(o ? std::make_unique<Type>(std::move(*o)) : nullptr)
    {
    }
    auto operator=(std::nullopt_t) noexcept -> OptionalType&
    {
        m_Ptr.reset();
        return *this;
    }
    auto operator=(const std::optional<Type>& o) -> OptionalType&
    {
        if (o)
        {
            *this = *o;
        }
        else
        {
            m_Ptr.reset();
        }
        return *this;
    }
    auto operator=(std::optional<Type>&& o) -> OptionalType&
    {
        if (o)
        {
            *this = std::move(*o);
        }
        else
        {
            m_Ptr.reset();
        }
        return *this;
    }
    // NOLINTNEXTLINE(google-explicit-constructor) -- Intentional implicit conversion to std::optional<Type>.
    operator std::optional<Type>() const
    {
        if (m_Ptr)
        {
            return *m_Ptr;
        }
        return std::nullopt;
    }
    auto operator=(const Type& v) -> OptionalType&
    {
        if (m_Ptr)
        {
            *m_Ptr = v;
        }
        else
        {
            m_Ptr = std::make_unique<Type>(v);
        }
        return *this;
    }
    auto operator=(Type&& v) -> OptionalType&
    {
        if (m_Ptr)
        {
            *m_Ptr = std::move(v);
        }
        else
        {
            m_Ptr = std::make_unique<Type>(std::move(v));
        }
        return *this;
    }
    auto operator=(const OptionalType& o) -> OptionalType&
    {
        if (this != &o)
        {
            if (o.m_Ptr)
            {
                if (m_Ptr)
                {
                    *m_Ptr = *o.m_Ptr;
                }
                else
                {
                    m_Ptr = std::make_unique<Type>(*o.m_Ptr);
                }
            }
            else
            {
                m_Ptr.reset();
            }
        }
        return *this;
    }
    auto operator=(OptionalType&&) noexcept -> OptionalType& = default;
    explicit operator bool() const noexcept
    {
        return m_Ptr != nullptr;
    }
    [[nodiscard]]
    auto HasValue() const noexcept -> bool
    {
        return m_Ptr != nullptr;
    }
    auto operator*() & noexcept -> Type&
    {
        return *m_Ptr;
    }
    auto operator*() const& noexcept -> const Type&
    {
        return *m_Ptr;
    }
    auto operator*() && noexcept -> Type&&
    {
        return std::move(*m_Ptr);
    }
    auto operator->() noexcept -> Type*
    {
        return m_Ptr.get();
    }
    auto operator->() const noexcept -> const Type*
    {
        return m_Ptr.get();
    }
    auto Value() & noexcept -> Type&
    {
        if (!m_Ptr)
        {
            std::fputs("internal error: OptionalType::value() on empty value\n", stderr);
            std::fflush(stderr);
            std::abort();
        }
        return *m_Ptr;
    }
    [[nodiscard]]
    auto Value() const& noexcept -> const Type&
    {
        if (!m_Ptr)
        {
            std::fputs("internal error: OptionalType::value() on empty value\n", stderr);
            std::fflush(stderr);
            std::abort();
        }
        return *m_Ptr;
    }
    template <class... Args>
    auto Emplace(Args&&... args) -> Type&
    {
        m_Ptr = std::make_unique<Type>(std::forward<Args>(args)...);
        return *m_Ptr;
    }
    void Reset() noexcept
    {
        m_Ptr.reset();
    }
    friend auto operator==(const OptionalType& a, const OptionalType& b) -> bool
    {
        return (!a.m_Ptr && !b.m_Ptr) || (a.m_Ptr && b.m_Ptr && *a.m_Ptr == *b.m_Ptr);
    }
    friend auto operator==(const OptionalType& a, std::nullopt_t) noexcept -> bool
    {
        return a.m_Ptr == nullptr;
    }
};
// 8-byte boxed Type defaulting to plain `void` when null: saves ~136 bytes per
// Expr node on Expr::cast_type, which is only populated on Cast / Simd /
// bound-call nodes (<2% of Exprs).
class CompactType
{
    std::unique_ptr<Type> m_Ptr;
    static auto DefaultType() noexcept -> const Type&
    {
        static const Type k_T;
        return k_T;
    }
    static auto IsPlainDefault(const Type& v) noexcept -> bool
    {
        return v.m_Form == Type::Form::Named && v.m_Name == "void" && !v.m_SelfSpelled && !v.m_ShareQualified &&
               v.m_Length == 0 && v.m_LengthText.Empty() && v.m_Spelling.Empty() && !v.m_LengthExpr && !v.m_Element &&
               !v.m_Error && !v.m_Traits && !v.m_Args && !v.m_Params;
    }

public:
    CompactType() noexcept = default;
    // NOLINTNEXTLINE(google-explicit-constructor) -- Transparent boxed Type wrapper.
    CompactType(const Type& v) : m_Ptr(IsPlainDefault(v) ? nullptr : std::make_unique<Type>(v))
    {
    }
    // NOLINTNEXTLINE(google-explicit-constructor) -- Transparent boxed Type wrapper.
    CompactType(Type&& v) : m_Ptr(IsPlainDefault(v) ? nullptr : std::make_unique<Type>(std::move(v)))
    {
    }
    CompactType(const CompactType& o) : m_Ptr(o.m_Ptr ? std::make_unique<Type>(*o.m_Ptr) : nullptr)
    {
    }
    CompactType(CompactType&&) noexcept = default;
    auto operator=(const Type& v) -> CompactType&
    {
        if (IsPlainDefault(v))
        {
            m_Ptr.reset();
        }
        else if (m_Ptr)
        {
            *m_Ptr = v;
        }
        else
        {
            m_Ptr = std::make_unique<Type>(v);
        }
        return *this;
    }
    auto operator=(Type&& v) -> CompactType&
    {
        if (IsPlainDefault(v))
        {
            m_Ptr.reset();
        }
        else if (m_Ptr)
        {
            *m_Ptr = std::move(v);
        }
        else
        {
            m_Ptr = std::make_unique<Type>(std::move(v));
        }
        return *this;
    }
    auto operator=(const CompactType& o) -> CompactType&
    {
        if (this != &o)
        {
            if (o.m_Ptr)
            {
                if (m_Ptr)
                {
                    *m_Ptr = *o.m_Ptr;
                }
                else
                {
                    m_Ptr = std::make_unique<Type>(*o.m_Ptr);
                }
            }
            else
            {
                m_Ptr.reset();
            }
        }
        return *this;
    }
    auto operator=(CompactType&&) noexcept -> CompactType& = default;
    [[nodiscard]]
    auto Present() const noexcept -> bool
    {
        return m_Ptr != nullptr;
    }
    [[nodiscard]]
    auto Get() const noexcept -> const Type&
    {
        return m_Ptr ? *m_Ptr : DefaultType();
    }
    // NOLINTNEXTLINE(google-explicit-constructor) -- Transparent boxed Type wrapper.
    operator const Type&() const noexcept
    {
        return Get();
    }
    auto operator->() const noexcept -> const Type*
    {
        return &Get();
    }
    void Reset() noexcept
    {
        m_Ptr.reset();
    }
};
// One argument of a parsed `<...>` list (D559): a type, or a constant
// expression (an integer literal or a braced `{ expr }`) for a `const`
// parameter. A bare name parses as a type; the checker decides later whether it
// names a const parameter.
struct TypeArgument
{
    Type m_Type;
    std::shared_ptr<const Expr> m_Value;
    Span m_Span;
    // RF2.d.6 (F-031): a checker-made argument already resolved (canonical
    // `mod.Name`, which the calling unit may not be able to spell);
    // instantiate_type takes it as is.
    bool m_Resolved = false;
};
using TypeArguments = std::vector<TypeArgument>;

// Bytes of distinct composite type names this thread has spelled (the interning
// cache's text).
auto InternedTypeNameBytes() -> size_t;
// Empties this thread's interning cache (types already built stay valid: they
// own their names and parts). check() calls it so the cache holds one
// compilation's types, not every compilation a long-lived thread (fuzzer,
// editor service) ever ran.
void ResetTypeInterning();
// Constant generic arguments carry their decimal spelling in a named Type.
// This tag test leaves validation of external spellings to the decoder.
auto IsConstArgument(const Type& t) -> bool;
// The shared Type of a primitive or other leaf name, so composites built on it
// intern.
auto CanonicalType(const TypeName& name) -> Type;

void AppendParameterKey(std::string& name, const Type& type, std::string_view owner = {});

} // namespace Agni
