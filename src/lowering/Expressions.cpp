#include "ir/Reflection.hpp"
#include "lowering/SourcePaths.hpp"
#include "lowering/api/ErrorTraces.hpp"
#include "lowering/api/Options.hpp"
#include "lowering/Backend.hpp"
#include "model/Annotation.hpp"
#include "model/Arena.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Display.hpp"
#include "model/LinkName.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/TypeIdentity.hpp"
#include "model/WideConstant.hpp"
#include "model/WideDecimal.hpp"
#include "source/Span.hpp"
#include "Target.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <functional>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Agni::Lowering
{
namespace
{
auto IndexContainerSymbol(const Expr& base) -> int
{
    if (base.m_Kind == Expr::Kind::Name && base.m_LinkName.Empty() && base.m_Symbol >= 0)
    {
        return base.m_Symbol;
    }
    if (base.m_Kind == Expr::Kind::Dereference && base.m_Args.size() == 1 && base.m_Args[0] &&
        base.m_Args[0]->m_Kind == Expr::Kind::Name && base.m_Args[0]->m_LinkName.Empty() &&
        base.m_Args[0]->m_Symbol >= 0)
    {
        return base.m_Args[0]->m_Symbol;
    }
    return -1;
}
} // namespace

// A runtime allocation (agni_allocate / agni_try_allocate) is untyped memory that now holds
// the payload: the one escape both `new` paths share.
auto Allocation(IrTypes& types, const Value& pointer, class IrType payload) -> Addr
{
    return Addr::Assume(types, pointer, payload);
}
auto Backend::Referent(const Expr& reference, const Type& type) -> Addr
{
    // A reference erases its referent's type in the IR.
    return Addr::Assume(m_Types, Expression(reference), Ir(type));
}
auto Backend::Address(const Expr& e) -> Addr
{
    switch (e.m_Kind)
    {
    case Expr::Kind::Name:
        return e.m_LinkName.Empty() ? Place(e.m_Symbol) : Constant(e.m_LinkName);
    case Expr::Kind::PlaceValue:
        if (!m_CompoundPlace && m_CompoundLate)
        {
            m_CompoundPlace = Address(*std::exchange(m_CompoundLate, nullptr));
        }
        if (!m_CompoundPlace)
        {
            FailInternal("internal error: compound operand outside its assignment");
            return {};
        }
        return *m_CompoundPlace;
    case Expr::Kind::Dereference:
    {
        // The pointer operand is a value (loads in it are accesses, checked: expression()
        // clears raw_place).
        const bool k_Skip = m_RawPlace;
        auto target = Referent(*e.m_Args[0], e.m_Type);
        if (e.m_Args[0]->m_Type.Pointer() && !k_Skip)
        {
            Aligned(target.Value(m_Types), e.m_Type, e.m_Span); // H2.4a: `*p` accesses the pointee
        }
        return target;
    }
    case Expr::Kind::Member:
    {
        const auto k_Base = Address(*e.m_Args[0]);
        return m_Fn.Field(k_Base, e.m_FieldIndices[0]);
    }
    case Expr::Kind::Index:
    {
        // PF1.c inlines a composite `const` as its literal: a constant literal base indexes its
        // shared read-only global in place, no per-use copy of the whole array (a 16 KiB QPACK
        // Huffman table was copied per decode).
        const Expr* base = e.m_Args[0].Get();
        if (base->m_Kind == Expr::Kind::Temporary && !base->m_Type.NeedsCleanup())
        {
            base = base->m_Args[0].Get();
        }
        if (const auto k_Global = ArrayConstant(*base))
        {
            const auto k_Index = Expression(*e.m_Args[1]);
            const auto k_Length = m_Fn.Integer(m_Types.I64(), std::to_string(base->m_Type.m_Length));
            Guard(m_Fn.Icmp(Pred::Uge, k_Index, k_Length), "P0006", e.m_Span);
            return m_Fn.Element(*k_Global, k_Index, true);
        }
        auto [pointer, length] = ArrayStorage(*e.m_Args[0]);
        const auto k_Index = Expression(*e.m_Args[1]); // a value: raw_place cleared
        const int k_Container = IndexContainerSymbol(*e.m_Args[0]);
        const bool k_InBounds = m_SafeOpt.m_Bounds && m_ActiveLoopIndexSymbol >= 0 && k_Container >= 0 &&
                                e.m_Args[1]->m_Kind == Expr::Kind::Name && e.m_Args[1]->m_LinkName.Empty() &&
                                e.m_Args[1]->m_Symbol == m_ActiveLoopIndexSymbol &&
                                m_ProvenInBoundsContainers.contains(k_Container);
        if (!k_InBounds)
        {
            const auto k_Outside = m_Fn.Icmp(Pred::Uge, k_Index, length);
            Guard(k_Outside, "P0006", e.m_Span);
        }
        if (e.m_Args[0]->m_Type.m_Length == Type::k_Unsized)
        {
            return m_Fn.Offset(pointer, k_Index);
        }
        return m_Fn.Element(pointer, k_Index, true);
    }
    case Expr::Kind::Temporary:
    {
        // A checker temporary (rvalue receiver, array base, owner dereference) lives until its
        // statement ends, where pending temporaries are dropped: a statement slot when in memory.
        StatementLocal(e.m_Symbol, e.m_Type);
        const auto& local = m_Locals.at(e.m_Symbol);
        if (Memory(e.m_Type))
        {
            Into(*e.m_Args[0], local.m_Slot);
        }
        else
        {
            m_Fn.Store(Expression(*e.m_Args[0]), local.m_Slot);
        }
        Consume(*e.m_Args[0]);
        if (e.m_Type.NeedsCleanup())
        {
            m_Fn.Store(m_Fn.Boolean(true), local.m_Live);
            m_PendingTemporaries.push_back(LocalResource(e.m_Symbol, e.m_Type));
        }
        return local.m_Slot;
    }
    case Expr::Kind::Integer:
    case Expr::Kind::Float:
    case Expr::Kind::Boolean:
    case Expr::Kind::Call:
    case Expr::Kind::Unary:
    case Expr::Kind::Binary:
    case Expr::Kind::Cast:
    case Expr::Kind::Initializer:
    case Expr::Kind::Null:
    case Expr::Kind::Present:
    case Expr::Kind::OptionalTest:
    case Expr::Kind::Borrow:
    case Expr::Kind::Move:
    case Expr::Kind::MethodCall:
    case Expr::Kind::New:
    case Expr::Kind::Variant:
    case Expr::Kind::Match:
    case Expr::Kind::Try:
    case Expr::Kind::Await:
    case Expr::Kind::ArrayLiteral:
    case Expr::Kind::ArrayRepeat:
    case Expr::Kind::Length:
    case Expr::Kind::Subslice:
    case Expr::Kind::RawAddress:
    case Expr::Kind::PointerMethod:
        FailInternal("internal error: non-place address requested");
        return {};
    }
}
auto Backend::BoxLabel(const Type& payload) -> Addr
{
    if (payload.m_Form == Type::Form::Named)
    {
        const auto k_Found = m_Program.m_Structures->find(payload.m_Name.Str());
        if (k_Found != m_Program.m_Structures->end() && k_Found->second->m_Closure)
        {
            return TypeLabel(Type{"closure"});
        }
    }
    return TypeLabel(payload);
}
// RF2.d.6 (F-043): a range [0, bound] an integer operand cannot leave, from its shape:
// `x & C` (C >= 0: the result keeps only C's bits), `x % C` (unsigned, C > 0) and `x >> k`
// (unsigned, constant k). nullopt = unknown. Lets `((raw >> 60) & 0xF) as u8` drop its P0004
// check, so --deny-panic-from sees no panic there.
static auto KnownBound(const Expr& e) -> std::optional<Wide>
{
    if (e.m_Constant)
    {
        return *e.m_Constant >= 0 ? std::optional<Wide>(*e.m_Constant) : std::nullopt;
    }
    if (e.m_Kind != Expr::Kind::Binary || e.m_Args.size() != 2 || !e.m_Type.Integer())
    {
        return std::nullopt;
    }
    const auto& left = *e.m_Args[0];
    const auto& right = *e.m_Args[1];
    if (e.m_Text == "&")
    {
        const auto k_A = KnownBound(left);
        const auto k_B = KnownBound(right);
        if (k_A && k_B)
        {
            return std::min(*k_A, *k_B);
        }
        return k_A ? k_A : k_B;
    }
    if (e.m_Text == "%" && !e.m_Type.SignedInt() && right.m_Constant && *right.m_Constant > 0)
    {
        return *right.m_Constant - 1;
    }
    if (e.m_Text == ">>" && !e.m_Type.SignedInt() && right.m_Constant && *right.m_Constant >= 0 &&
        *right.m_Constant < e.m_Type.Bits())
    {
        return static_cast<Wide>(static_cast<unsigned _BitInt(256)>(KnownBound(left).value_or(Maximum(left.m_Type))) >>
                                 static_cast<unsigned>(*right.m_Constant));
    }
    return std::nullopt;
}
// A pointer to `e`'s value, readable until other user code runs. Places are not copied.
auto Backend::View(const Expr& e) -> Addr
{
    if (e.m_IsPlace)
    {
        return Address(e);
    }
    if (e.m_Type.NeedsCleanup())
    {
        // The owned temporary stays authoritative until a consumer clears its flag.
        const auto& resource = OwnedTemporary(e);
        Construct(e, resource.m_Pointer);
        m_Fn.Store(m_Fn.Boolean(true), resource.m_Flag);
        m_PendingTemporaries.push_back(resource);
        return resource.m_Pointer;
    }
    if (e.m_Kind == Expr::Kind::Member)
    {
        return Field(e);
    }
    auto dest = Scratch(e.m_Type);
    if (!Memory(e.m_Type))
    {
        // H4.2c: a scalar rvalue (a niche `T*?` call result) is spilled, not constructed.
        m_Fn.Store(Expression(e), dest);
        return dest;
    }
    Construct(e, dest);
    return dest;
}
// The field of an rvalue struct, read in place from its materialised base.
auto Backend::Field(const Expr& e) -> Addr
{
    const auto k_Base = View(*e.m_Args[0]);
    return m_Fn.Field(k_Base, e.m_FieldIndices[0]);
}
auto Backend::Expression(const Expr& e) -> Value
{
    if (HasFailure())
    {
        return {};
    }
    if (Memory(e.m_Type))
    {
        FailInternal("internal error: memory value lowered as an SSA value");
        return {};
    }
    const ValueScope k_ValueScope(m_RawPlace); // H2.4a nit: a value is never a `&raw` operand
    const DebugRestore k_At(*this, e.m_Span.m_Start);
    // Claim the owned slot before the operands so slot numbering stays pre-order.
    const bool k_Owned = e.m_Kind != Expr::Kind::Temporary && e.m_Type.NeedsCleanup() && !e.m_IsPlace;
    const ResourceSlot* resource = k_Owned ? &OwnedTemporary(e) : nullptr;
    // A scalar result never points into scratch (borrows reach places or Temporary slots), so
    // the copies built for it, such as `make().tag`'s struct, are dead once it is computed.
    const auto k_Mark = m_TakenScratch.size();
    auto value = ExpressionValue(e);
    ReleaseScratch(k_Mark);
    if (HasFailure())
    {
        if (m_FailureKind == LowerFailureKind::None && m_Fn.HasError())
        {
            FailInternal(std::string(m_Fn.Error()));
        }
        return {};
    }
    // The producer's own result type against the Agni type: a producer that emitted the wrong
    // width is a lowering bug, caught here rather than by every consumer.
    if (e.m_Type.m_Name == "void")
    {
        if (value || value.m_Ref)
        {
            FailInternal(TypeMismatchMessage("expression", "no value",
                                             value.m_Type ? value.m_Type.Text() : std::string("untyped value"),
                                             m_Fn.Function()));
            return {};
        }
    }
    else if (value.m_Type != Ir(e.m_Type))
    {
        if (HasFailure())
        {
            return {};
        }
        FailInternal(TypeMismatchMessage("expression", Ir(e.m_Type).Text(),
                                         value.m_Type ? value.m_Type.Text() : std::string("no value"),
                                         m_Fn.Function()));
        return {};
    }
    if (resource)
    {
        m_Fn.Store(value, resource->m_Pointer);
        m_Fn.Store(m_Fn.Boolean(true), resource->m_Flag);
        m_PendingTemporaries.push_back(*resource);
    }
    return value;
}
auto Backend::ExpressionValue(const Expr& e) -> Value
{
    if (e.m_Constant)
    {
        // Fault injection (ir-width): the constant at the wrong width.
        return m_Fn.Integer(m_Options.m_WidthFault ? m_Types.I64() : Ir(e.m_Type), WideDecimal(*e.m_Constant));
    }
    if (e.m_FloatingConstant)
    {
        return m_Fn.FloatingConstant(Ir(e.m_Type), FloatingBits(*e.m_FloatingConstant));
    }
    if (e.m_Kind == Expr::Kind::Integer && (e.m_Literal == Expr::Literal::Text || e.m_Literal == Expr::Literal::Bytes))
    {
        // L4: `@build::embed` bytes share the static text constant ({ptr, len} like StringView).
        return TextView(e.m_Text);
    }
    if (e.m_Kind == Expr::Kind::Integer && e.m_Literal == Expr::Literal::DirEntries)
    {
        return EmbedDirView(e);
    }
    switch (e.m_Kind)
    {
    case Expr::Kind::Await:
        FailInternal("internal error: await outside its suspension statement");
        return {};
    case Expr::Kind::Try:
        return Attempt(e);
    case Expr::Kind::Match:
        return MatchExpression(e);
    case Expr::Kind::New:
    {
        // The payload is fully built before allocation, so nested `new` allocates first.
        const auto& payload = *e.m_Type.m_Element;
        const bool k_InMemory = Memory(payload);
        Addr built;
        Value value;
        if (k_InMemory)
        {
            built = View(*e.m_Args[0]);
        }
        else
        {
            value = Expression(*e.m_Args[0]);
        }
        auto [ln, col] = m_Source->Position(e.m_Span.m_Start);
        const auto k_Label = BoxLabel(payload).Value(m_Types);
        // R5.1a: the payload's own alignment (`@layout::align(64)` gets a 64-aligned block).
        const auto k_Held = Ir(payload);
        auto allocated =
            m_Fn.Call(m_Module.LookupCallee("agni_allocate"),
                      {m_Fn.SizeOf(k_Held), m_Fn.Integer(m_Types.I64(), std::to_string(m_Types.Alignment(k_Held))),
                       k_Label, m_SourceGlobal.Value(m_Types), m_Fn.Integer(m_Types.I32(), std::to_string(ln)),
                       m_Fn.Integer(m_Types.I32(), std::to_string(col))});
        if (!allocated)
        {
            return {};
        }
        const auto k_Pointer = Allocation(m_Types, *allocated, Ir(payload));
        if (k_InMemory)
        {
            Copy(k_Pointer, built);
        }
        else
        {
            m_Fn.Store(value, k_Pointer);
        }
        Consume(*e.m_Args[0]);
        return k_Pointer.Value(m_Types);
    }
    case Expr::Kind::Borrow:
        if (e.m_ParamsPack && e.m_Args[0]->m_Args[0]->m_Args.empty())
        {
            // R5.8a (D617): `f()` on a `params` fn = an empty view, no array: a dangling
            // pointer aligned for the element (never null: `Slice<T>?` may use the niche).
            const auto k_Align = m_Types.Alignment(Ir(*e.m_Type.m_Element->m_Element));
            const auto k_I64 = m_Types.I64();
            const auto k_Pointer =
                m_Fn.PointerOffset(m_Fn.NullPointer(), m_Types.I8(),
                                   m_Fn.Integer(k_I64, std::to_string(std::max<uint64_t>(k_Align, 1))), false);
            const auto k_View = m_Fn.Insert(m_Fn.Poison(Ir(e.m_Type)), k_Pointer, 0);
            return m_Fn.Insert(k_View, m_Fn.Integer(k_I64, "0"), 1);
        }
        if (e.m_Type.Slice())
        {
            auto [pointer, length] = ArrayStorage(*e.m_Args[0]);
            const auto k_Empty = m_Fn.Poison(Ir(e.m_Type));
            const auto k_View = m_Fn.Insert(k_Empty, pointer.Value(m_Types), 0);
            return m_Fn.Insert(k_View, length, 1);
        }
        return Address(*e.m_Args[0]).Value(m_Types);
    case Expr::Kind::RawAddress:
    {
        // The place's address, no load (history.md#raw-memory Provenance lowering); no access, so
        // no alignment check on a `*p` inside it (H2.4a). Index bounds checks still run.
        const bool k_Outer = m_RawPlace;
        m_RawPlace = true;
        auto place = Address(*e.m_Args[0]).Value(m_Types);
        m_RawPlace = k_Outer;
        return place;
    }
    case Expr::Kind::Index:
        return m_Fn.Load(Address(e));
    case Expr::Kind::Length:
        return ArrayStorage(*e.m_Args[0]).second;
    case Expr::Kind::Subslice:
        return Subslice(e);
    case Expr::Kind::PointerMethod:
    {
        if (!e.m_Type.NullNiche())
        {
            return PointerMethod(e, nullptr);
        }
        // H4.2c: a `T*?` result (wrapping_* / with_addr, D588) is None exactly at address 0.
        Value present;
        const auto k_Pointer = PointerMethod(e, &present);
        return present ? m_Fn.Select(present, k_Pointer, m_Fn.NullPointer()) : k_Pointer;
    }
    case Expr::Kind::Null:
        if (e.m_Type.NullNiche())
        {
            return m_Fn.NullPointer();
        }
        FailInternal("internal error: memory aggregate lowered as an SSA value");
        return {};
    case Expr::Kind::Present:
        if (e.m_Type.NullNiche())
        {
            // `some(p)` of a never-null `T*` / code pointer is the word itself.
            if (const auto& inner = *e.m_Args[0];
                inner.m_Kind == Expr::Kind::PointerMethod &&
                (inner.m_Text == "with_exposed_provenance" || inner.m_Text == "without_provenance"))
            {
                Value present;
                const auto k_Pointer = PointerMethod(inner, &present);
                return m_Fn.Select(present, k_Pointer, m_Fn.NullPointer());
            }
            auto value = Expression(*e.m_Args[0]);
            Consume(*e.m_Args[0]);
            return value;
        }
        FailInternal("internal error: memory aggregate lowered as an SSA value");
        return {};
    case Expr::Kind::ArrayLiteral:
        if (e.m_Type.Simd())
        {
            return SimdLiteral(e);
        }
        FailInternal("internal error: memory aggregate lowered as an SSA value");
        return {};
    case Expr::Kind::Initializer:
    case Expr::Kind::ArrayRepeat:
        FailInternal("internal error: memory aggregate lowered as an SSA value");
        return {};
    case Expr::Kind::Variant:
    {
        if (e.m_Type.m_Form == Type::Form::Named && m_Program.m_Enumerations)
        {
            if (const auto k_En = m_Program.m_Enumerations->find(e.m_Type.m_Name);
                k_En != m_Program.m_Enumerations->end() && k_En->second->HasBackingInt())
            {
                if (e.m_Symbol < 0)
                {
                    FailInternal("internal error: variant '" + e.m_Text + "' has no resolved tag");
                    return {};
                }
                const auto& var = k_En->second->m_Variants.at(static_cast<size_t>(e.m_Symbol));
                return m_Fn.Integer(Ir(e.m_Type), WideDecimal(var.m_DiscriminantValue));
            }
        }
        FailInternal("internal error: memory aggregate lowered as an SSA value");
        return {};
    }
    case Expr::Kind::Dereference:
        return m_Fn.Load(Address(e));
    case Expr::Kind::Move:
    {
        auto value = Expression(*e.m_Args[0]);
        MovedOut(*e.m_Args[0]);
        return value;
    }
    case Expr::Kind::Temporary:
    case Expr::Kind::PlaceValue: // c7: `a op= b`'s old value
        return m_Fn.Load(Address(e));
    case Expr::Kind::OptionalTest:
    {
        const auto k_Optional = View(*e.m_Args[0]);
        const auto k_Present = OptionalPresent(k_Optional, e.m_Args[0]->m_Type);
        return e.m_Text == "!=" ? k_Present : m_Fn.Binary(BinOp::Xor, k_Present, m_Fn.Boolean(true));
    }
    case Expr::Kind::Name:
        if (e.m_DynSlot == Expr::k_FnPointerSlot)
        {
            return FunctionPointer(e.m_LinkName); // R4d d2
        }
        if (e.m_Type.m_Name == "void")
        {
            return {}; // a generic R = void local (statements.cpp Binding stores nothing)
        }
        return m_Fn.Load(Address(e));
    case Expr::Kind::Member:
    {
        // An integer read cannot retain a borrow of its temporary base. Read the producer's
        // slot directly so expression() can recycle scratch after the load. view() still
        // keeps an owned result alive through statement cleanup. Address-taking uses address().
        const auto& base = *e.m_Args[0];
        if (e.m_Type.Integer() && base.m_Kind == Expr::Kind::Temporary && !m_AsyncFrame && !base.m_Args[0]->m_IsPlace &&
            Memory(base.m_Type))
        {
            return m_Fn.Load(m_Fn.Field(View(*base.m_Args[0]), e.m_FieldIndices[0]));
        }
        return m_Fn.Load(e.m_IsPlace ? Address(e) : Field(e));
    }
    case Expr::Kind::Call:
        return CallValue(e, {});
    case Expr::Kind::Cast:
        if (e.m_Type.InterfaceReference() && e.m_LinkName != k_RefOnceVtable && e.m_Args[0]->m_Type.Reference() &&
            e.m_Args[0]->m_Type.m_Element && e.m_Args[0]->m_Type.m_Element->m_Form == Type::Form::Owner &&
            e.m_Args[0]->m_Type.m_Element->m_Element &&
            e.m_Args[0]->m_Type.m_Element->m_Element->m_Form == Type::Form::Interface)
        {
            // d4 slice 3 (D753) + L-DX.6: `&f` of an `own Fn(..)` / `own I` viewed as `&Fn(..)` /
            // `&I`: the same {data, vtable} fat pair loaded from the owner slot.
            return m_Fn.Load(Referent(*e.m_Args[0], *e.m_Args[0]->m_Type.m_Element));
        }
        if (e.m_Type.InterfaceReference() || (e.m_Type.m_Form == Type::Form::Owner && e.m_Type.m_Element &&
                                              e.m_Type.m_Element->m_Form == Type::Form::Interface))
        {
            return InterfaceReference(e);
        }
        if (e.m_Args[0]->m_Type.StringView())
        {
            // D780: a StringView (lang item struct, in memory) -> its field 0 `Slice<u8>`
            // (text slicing reads the bytes this way).
            return m_Fn.Load(m_Fn.Field(View(*e.m_Args[0]), 0));
        }
        return Cast(Expression(*e.m_Args[0]), e.m_Args[0]->m_Type, e.m_Type, e.m_Span,
                    e.m_Args[0]->m_Type.Integer() ? KnownBound(*e.m_Args[0]) : std::nullopt);
    case Expr::Kind::Unary:
    {
        auto a = Expression(*e.m_Args[0]);
        if (e.m_Text == "+")
        {
            return a;
        }
        if (e.m_Type.Simd())
        {
            return SimdUnary(e, a);
        }
        if (e.m_Text == "!")
        {
            return m_Fn.Binary(BinOp::Xor, a, m_Fn.Boolean(true));
        }
        if (e.m_Text == "~")
        {
            return m_Fn.Binary(BinOp::Xor, a, m_Fn.Integer(a.m_Type, "-1"));
        }
        if (e.m_Text == "-%")
        {
            return m_Fn.Binary(BinOp::Sub, m_Fn.Integer(a.m_Type, "0"), a);
        }
        if (e.m_Type.Floating())
        {
            return m_Fn.Fneg(a);
        }
        Expr subtract;
        subtract.m_Text = "-";
        subtract.m_Span = e.m_Span;
        auto dummy = MakeExpr();
        dummy->m_Type = e.m_Type;
        subtract.m_Args.push_back(std::move(dummy));
        return Arithmetic(subtract, m_Fn.Integer(a.m_Type, "0"), a);
    }
    case Expr::Kind::Binary:
    {
        if (e.m_Text == "??")
        {
            return Coalesce(e);
        }
        const auto k_A = Expression(*e.m_Args[0]);
        if (e.m_Text == "&&" || e.m_Text == "||")
        {
            auto origin = m_Fn.Current();
            const auto k_Rhs = Label();
            const auto k_End = Label();
            const bool k_Conjunction = e.m_Text == "&&";
            m_Fn.Br(k_A, k_Conjunction ? k_Rhs : k_End, k_Conjunction ? k_End : k_Rhs);
            Begin(k_Rhs);
            const auto k_B = Expression(*e.m_Args[1]);
            auto rightOrigin = m_Fn.Current();
            Jump(k_End);
            Begin(k_End);
            return m_Fn.Phi(m_Types.I1(), {{m_Fn.Boolean(!k_Conjunction), origin}, {k_B, rightOrigin}});
        }
        const auto k_B = Expression(*e.m_Args[1]);
        return Arithmetic(e, k_A, k_B);
    }
    case Expr::Kind::Integer:
    case Expr::Kind::Float:
    case Expr::Kind::Boolean:
    case Expr::Kind::MethodCall:
        FailInternal("internal error: unchecked literal reached LLVM lowering");
        return {};
    }
}
// history.md#raw-memory Provenance lowering: `inbounds` GEP only for add / sub / offset; `addr` /
// `with_addr` / `diff` read the address with `ptrtoaddr` (no expose, D580); `ptrtoint` only for
// `expose_provenance`; casts are no-ops on the opaque `ptr`.
auto Backend::CallerLocation(const Expr& e) -> Addr
{
    const auto& unit = *m_Program.m_Units[m_CurrentUnit];
    const auto k_Path =
        RemapSourcePath(unit.m_RuntimePath.empty() ? m_Source->m_Path : unit.m_RuntimePath, m_Options.m_Remap);
    const auto& fnName = e.m_LinkName;
    const auto [k_Line, k_Column] = m_Source->Position(e.m_Span.m_Start);
    const auto k_FileSym = TextGlobalName(k_Path);
    const auto k_FnSym = TextGlobalName(fnName);
    const auto k_I32 = m_Types.I32();
    const auto k_I64 = m_Types.I64();
    const auto k_RecordType = m_Types.Literal({m_Types.Ptr(), k_I64, m_Types.Ptr(), k_I64, k_I32, k_I32}, true);
    const auto k_Init =
        Init::Record(k_RecordType, {Init::Address(k_FileSym), Init::Integer(std::to_string(k_Path.size())),
                                    Init::Address(k_FnSym), Init::Integer(std::to_string(fnName.Size())),
                                    Init::Integer(std::to_string(k_Line)), Init::Integer(std::to_string(k_Column))});
    // Distinct call sites must keep distinct static record addresses for Caller.id() (VG G4),
    // so emit `private constant` without `unnamed_addr`.
    return m_Module.Global("@.caller." + std::to_string(m_CallerCounter++), "private constant", k_RecordType, k_Init);
}
} // namespace Agni::Lowering
