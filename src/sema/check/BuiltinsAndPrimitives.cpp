#include "sema/CheckerInternal.hpp"

#include <algorithm>
#include <cstddef>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace Agni
{

// H4.2 (history.md#memory-model B, D-H4.3): `Atomic<T>` from std::atomic (an instance), or
// null.
auto Checker::AtomicStructure(const Type& type) const -> const Structure*
{
    const Type* viewed = &type;
    while (viewed->Reference() || viewed->m_Form == Type::Form::Owner)
    {
        viewed = viewed->m_Element.get();
    }
    if (viewed->m_Form != Type::Form::Named)
    {
        return nullptr;
    }
    const auto k_Found = m_Program.m_Structures->find(viewed->m_Name.Str());
    if (k_Found == m_Program.m_Structures->end())
    {
        return nullptr;
    }
    const Structure* atomic = k_Found->second;
    if (!m_Program.IsLangItem(LangItem::Atomic, atomic) || atomic->m_InstanceArgs.size() != 1)
    {
        return nullptr;
    }
    return atomic;
}
// The result type of an Atomic<T> method (hints), or nothing.
auto Checker::AtomicMethodType(const Type& receiver, const std::string& name, Span span) -> std::optional<Type>
{
    const Structure* atomic = AtomicStructure(receiver);
    bool isExplicit = false;
    const auto* op = atomic ? FindAtomicMethod(name, isExplicit) : nullptr;
    if (!op)
    {
        return std::nullopt;
    }
    const Type& value = atomic->m_InstanceArgs[0];
    if (op->m_Name == "store")
    {
        return Type{"void"};
    }
    if (op->m_Orders == 2)
    {
        auto out = ResolveLocalType(m_Program, m_Unit, m_Scopes, Type::Result(value, value), span);
        return Aborted() ? std::nullopt : std::optional<Type>{std::move(out)};
    }
    return value;
}
// The type `MemoryOrder` (std::atomic), loaded whenever Atomic<T> / a fence is in use.
auto Checker::MemoryOrderType(Span span) -> Type
{
    if (const auto* order = m_Program.LangEnum(LangItem::MemoryOrder))
    {
        return order->m_Type;
    }
    FailNonthrowing(m_S, "E0801", "atomic ordering requires the shipped MemoryOrder declaration", span);
    return Type{};
}
// E0861: an ordering argument must be a `MemoryOrder` case written at the call
// (`.acquire`, `MemoryOrder.acquire`) and valid for the operation (`role`).
auto Checker::AtomicOrder(E& arg, std::string_view role) -> std::string
{
    const Type k_OrderType = MemoryOrderType(arg->m_Span);
    if (Aborted())
    {
        return {};
    }
    Expression(arg, k_OrderType);
    if (Aborted())
    {
        return {};
    }
    std::string name;
    if (arg->m_Kind == Expr::Kind::Variant && arg->m_Args.empty())
    {
        const auto k_Dot = arg->m_Text.find_last_of('.');
        name = k_Dot == std::string::npos ? arg->m_Text : arg->m_Text.substr(k_Dot + 1);
    }
    if (name.empty())
    {
        FailNonthrowing(m_S, "E0861",
                        "a memory order must be a constant `MemoryOrder` case written at the call "
                        "(`.acquire`), not a computed value",
                        arg->m_Span);
        return {};
    }
    const bool k_ReleaseLike = name == "release" || name == "acq_rel";
    const bool k_AcquireLike = name == "acquire" || name == "acq_rel";
    std::string_view why;
    if (role == "load" && k_ReleaseLike)
    {
        why = "a load cannot release; use .acquire, .relaxed or .seq_cst";
    }
    else if (role == "store" && k_AcquireLike)
    {
        why = "a store cannot acquire; use .release, .relaxed or .seq_cst";
    }
    else if (role == "failure" && k_ReleaseLike)
    {
        why = "a failed compare_exchange only loads, so its failure order cannot release; "
              "use .acquire, .relaxed or .seq_cst";
    }
    else if (role == "fence" && name == "relaxed")
    {
        why = "a relaxed fence orders nothing; use .acquire, .release, .acq_rel or .seq_cst";
    }
    if (!why.empty())
    {
        FailNonthrowing(m_S, "E0861", std::string("invalid memory order .").append(name).append(": ").append(why),
                        arg->m_Span);
        return {};
    }
    return name;
}
// E0860: only lock-free atomics exist (spec 12 Atomics rule 2, history.md#memory-model B
// table). The type check runs where an `Atomic<T>` instance is made (`AtomicLockFree`), so
// the operation check only has the operation / T match left.
void Checker::AtomicWidth(const Type& value, const AtomicOperation& op, Span span)
{
    if (value.m_Form == Type::Form::Parameter)
    {
        return; // a generic body: each instance is checked at its own calls
    }
    const bool k_Pointer = value.Pointer() || value.NullNiche(); // H4.2c: `T*?` too
    const bool k_Flag = value.m_Form == Type::Form::Named && value.m_Name.Str() == "bool";
    if (!AtomicMethodAllowed(op, k_Pointer, k_Flag))
    {
        FailNonthrowing(m_S, "E0102",
                        std::string(op.m_Name)
                            .append(" needs an integer Atomic<T>; `")
                            .append(DisplayType(value))
                            .append(k_Pointer ? "` atomics have load / store / swap / compare_exchange "
                                                "only"
                                              : "` atomics have no arithmetic or nand; use fetch_and / "
                                                "fetch_or / fetch_xor"),
                        span);
        return;
    }
}
// `a.load()`, `a.store_explicit(v, .release)`, ..: rewritten to Expr::Kind::PointerMethod
// `atomic.<op>` (args = `&Atomic<T>` + the values, link_name = the orderings `a[,b]`,
// cast_type = T); false when `e` is no Atomic<T> method.
auto Checker::AtomicMethod(E& e) -> bool
{
    bool isExplicit = false;
    const AtomicOperation* op = FindAtomicMethod(e->m_Text, isExplicit);
    if (!op)
    {
        return false;
    }
    const auto k_ReceiverHint = Hint(e->m_Args[0]);
    if (Aborted())
    {
        return false;
    }
    const Structure* atomic = k_ReceiverHint ? AtomicStructure(*k_ReceiverHint) : nullptr;
    if (!atomic)
    {
        return false;
    }
    const Type k_Value = atomic->m_InstanceArgs[0];
    const size_t k_Want = 1 + op->m_Values + (isExplicit ? op->m_Orders : 0);
    if (e->m_TypeArgs)
    {
        FailNonthrowing(m_S, "E0127", std::string(e->m_Text).append(" is not generic; drop the type arguments"),
                        e->m_Span);
        return false;
    }
    if (e->m_Args.size() != k_Want)
    {
        FailNonthrowing(m_S, "E0127",
                        std::string(e->m_Text)
                            .append(" takes ")
                            .append(std::to_string(k_Want - 1))
                            .append(k_Want == 2 ? " argument" : " arguments"),
                        e->m_Span);
        return false;
    }
    AtomicWidth(k_Value, *op, e->m_Span);
    if (Aborted())
    {
        return false;
    }
    Expression(e->m_Args[0]);
    if (Aborted())
    {
        return false;
    }
    Receiver(e->m_Args[0], Type::Compose(Type::Form::SharedReference, atomic->m_Type));
    if (Aborted())
    {
        return false;
    }
    for (size_t i = 1; i <= op->m_Values; ++i)
    {
        Expression(e->m_Args[i], k_Value);
        if (Aborted())
        {
            return false;
        }
    }
    std::string orders = "seq_cst";
    if (isExplicit)
    {
        const std::string_view k_Role = op->m_Name == "load" ? "load" : op->m_Name == "store" ? "store" : "rmw";
        orders = AtomicOrder(e->m_Args[1 + op->m_Values], k_Role);
        if (Aborted())
        {
            return false;
        }
        if (op->m_Orders == 2)
        {
            orders.append(",").append(AtomicOrder(e->m_Args[2 + op->m_Values], "failure"));
            if (Aborted())
            {
                return false;
            }
        }
        e->m_Args.resize(1 + op->m_Values); // constant cases: nothing to evaluate
    }
    else if (op->m_Orders == 2)
    {
        orders = "seq_cst,seq_cst";
    }
    e->m_Kind = Expr::Kind::PointerMethod;
    e->m_LinkName = orders;
    e->m_CastType = k_Value;
    e->m_IsPlace = false;
    if (op->m_Name == "store")
    {
        e->m_Type = Type{"void"};
    }
    else if (op->m_Orders == 2)
    {
        e->m_Type = ResolveLocalType(m_Program, m_Unit, m_Scopes, Type::Result(k_Value, k_Value), e->m_Span);
        if (Aborted())
        {
            return false;
        }
    }
    else
    {
        e->m_Type = k_Value;
    }
    e->m_Text = std::string("atomic.").append(op->m_Name);
    return true;
}
// `atomic::fence(.acquire)` / `atomic::compiler_fence(.seq_cst)`; false for any other call.
// H4.2b (D867): also the bare `fence(..)` after `import std::atomic::fence;`.
auto Checker::AtomicFence(E& e) -> bool
{
    if (m_Scopes.HasLocalRoot(e->m_Text))
    {
        return false;
    }
    std::string name;
    if (const auto k_Local = m_Functions.find(e->m_Text);
        k_Local != m_Functions.end() && e->m_Text.find('.') == std::string::npos)
    {
        if (m_Program.BuiltinFamily(*k_Local->second) != BuiltinFamily::Atomic)
        {
            return false;
        }
        name = k_Local->second->m_Name;
    }
    else
    {
        const auto k_Selected = FindModuleMember(m_Program, m_Unit, e->m_Text);
        if (!k_Selected || m_Program.BuiltinFamily(*k_Selected->first, k_Selected->second) != BuiltinFamily::Atomic)
        {
            return false;
        }
        name = k_Selected->second;
    }
    if (e->m_TypeArgs || e->m_Args.size() != 1)
    {
        FailNonthrowing(m_S, "E0127", name + " takes one argument: the MemoryOrder", e->m_Span);
        return false;
    }
    e->m_LinkName = AtomicOrder(e->m_Args[0], "fence");
    if (Aborted())
    {
        return false;
    }
    e->m_Args.clear();
    e->m_Kind = Expr::Kind::PointerMethod;
    e->m_Text = "atomic." + name;
    e->m_Type = Type{"void"};
    e->m_IsPlace = false;
    return true;
}
// Built-in array/view methods: `len()` gives usize; `slice(start, end)` gives a view that is
// mutable when the receiver is a mutable reference (the checker refines this by expectation).
auto Checker::ArrayMethod(const Type& receiver, const std::string& name) -> std::optional<Type>
{
    auto viewed = receiver;
    while (viewed.Reference() || viewed.m_Form == Type::Form::Owner)
    {
        viewed = *viewed.m_Element;
    }
    auto type = receiver;
    while (type.Reference() || type.m_Form == Type::Form::Owner)
    {
        type = *type.m_Element;
    }
    if (type.m_Form != Type::Form::Array)
    {
        return {};
    }
    if (name == "len")
    {
        return Type{"usize"};
    }
    if (name == "slice")
    {
        return Type::Compose(receiver.m_Form == Type::Form::MutableReference ? Type::Form::MutableReference
                                                                             : Type::Form::SharedReference,
                             Type::Array(*type.m_Element, Type::k_Unsized));
    }
    // H2.2c (D573): a view's data pointer (checked where the call is, raw_view callers).
    if (receiver.Slice() && (name == "as_ptr" || name == "as_mut_ptr"))
    {
        return Type::Compose(name == "as_ptr" ? Type::Form::ConstPointer : Type::Form::Pointer, *type.m_Element);
    }
    return {};
}
auto Checker::LookupPointerMethodInfo(const std::string& name) -> std::optional<Checker::PointerMethodInfo>
{
    using O = PointerOperand;
    static const std::map<std::string, PointerMethodInfo, std::less<>> k_Table{
        {"add", {true, true, O::Count}},
        {"sub", {true, true, O::Count}},
        {"offset", {true, true, O::Offset}},
        {"wrapping_add", {false, true, O::Count}},
        {"wrapping_sub", {false, true, O::Count}},
        {"wrapping_offset", {false, true, O::Offset}},
        {"diff", {true, true, O::Origin}},
        {"addr", {false, false, O::None}},
        {"with_addr", {false, false, O::Address}},
        {"expose_provenance", {false, false, O::None}},
        {"cast", {false, false, O::None}},
        {"cast_mut", {false, false, O::None}},
        {"cast_const", {false, false, O::None}},
        // H2.2b access (spec 15 Raw memory rule 3): all unsafe, all need a sized pointee.
        {"read", {true, true, O::None}},
        {"read_unaligned", {true, true, O::None}},
        {"read_volatile", {true, true, O::None}},
        {"write", {true, true, O::Value}},
        {"write_unaligned", {true, true, O::Value}},
        {"write_volatile", {true, true, O::Value}},
        {"drop_in_place", {true, true, O::None}},
    };
    const auto k_Found = k_Table.find(name);
    return k_Found == k_Table.end() ? std::nullopt : std::optional{k_Found->second};
}
// The result type of `receiver.name(..)` (receiver a pointer, name in the table); nothing
// when it depends on a missing or wrong `cast<U>` argument or a wrong cast direction.
auto Checker::PointerMethodType(const Type& receiver, const std::string& name, const TypeArguments* typeArgs)
    -> std::optional<Type>
{
    if (name == "add" || name == "sub" || name == "offset")
    {
        return receiver;
    }
    if (name.starts_with("wrapping_") || name == "with_addr")
    {
        return Type::Compose(Type::Form::Optional, receiver);
    }
    if (name == "diff")
    {
        return Type{"isize"};
    }
    if (name.starts_with("read"))
    {
        return *receiver.m_Element;
    }
    if (name.starts_with("write") || name == "drop_in_place")
    {
        return Type{"void"};
    }
    if (name == "addr" || name == "expose_provenance")
    {
        return Type{"usize"};
    }
    if (name == "cast")
    {
        if (!typeArgs || typeArgs->size() != 1 || (*typeArgs)[0].m_Value)
        {
            return {};
        }
        // RF1.k (Rhift F-014): resolve `U*` as a whole, so a `c opaque` U is a pointee
        // (forming `U*` needs no size), not a refused value type (E0607).
        auto out = ResolveLocalType(m_Program, m_Unit, m_Scopes, Type::Compose(receiver.m_Form, (*typeArgs)[0].m_Type),
                                    (*typeArgs)[0].m_Span);
        return Aborted() ? std::nullopt : std::optional<Type>{std::move(out)};
    }
    if (name == "cast_mut" && receiver.m_Form == Type::Form::ConstPointer)
    {
        return Type::Compose(Type::Form::Pointer, *receiver.m_Element);
    }
    if (name == "cast_const" && receiver.m_Form == Type::Form::Pointer)
    {
        return Type::Compose(Type::Form::ConstPointer, *receiver.m_Element);
    }
    return {};
}
void Checker::PointerMethod(E& e)
{
    const auto k_OptInfo = LookupPointerMethodInfo(e->m_Text);
    if (!k_OptInfo)
    {
        FailNonthrowing(m_S, "E0102", "'" + e->m_Text + "' is a pointer method", e->m_Span);
        return;
    }
    const auto k_Info = *k_OptInfo;
    Expression(e->m_Args[0]);
    if (Aborted())
    {
        return;
    }
    const Type k_ReceiverType = e->m_Args[0]->m_Type;
    if (!k_ReceiverType.Pointer())
    {
        FailNonthrowing(m_S, "E0102", "'" + e->m_Text + "' is a pointer method", e->m_Span);
        return;
    }
    const bool k_Access =
        e->m_Text.starts_with("read") || e->m_Text.starts_with("write") || e->m_Text == "drop_in_place";
    if (k_Info.m_Unsafe && m_UnsafeDepth == 0)
    {
        RecordStop(m_S, DiagnosticRules::Error(
                            m_S, DiagnosticRules::k_MissingUnsafe, e->m_Span,
                            "'p." + e->m_Text + "' requires an `unsafe { }` block (" +
                                (k_Access              ? std::string("p must point to a live, initialized value")
                                 : e->m_Text == "diff" ? std::string("both pointers must be in one allocation")
                                                       : "the result must stay inside one allocation; wrapping_" +
                                                             e->m_Text + " is the safe form") +
                                ")",
                            "unsafe-operation",
                            "Verify the operation's safety requirements before introducing an unsafe block."));
        return;
    }
    if (k_Access && !e->m_Text.starts_with("read") && k_ReceiverType.m_Form != Type::Form::Pointer)
    {
        FailNonthrowing(m_S, "E0102",
                        "'" + e->m_Text +
                            "' writes through the pointer; it needs a `T*`, not `const T*` "
                            "(cast_mut() if the memory is mutable)",
                        e->m_Span);
        return;
    }
    // H2.2b slice 2 (D663): every sized pointee reads / writes, aggregates and owners too
    // (read = bitwise move out, write = no drop of the old value, A15 / A16); an unsized
    // array pointee never forms (E0102 "unsized arrays exist only behind views").
    if (e->m_TypeArgs && e->m_Text != "cast")
    {
        FailNonthrowing(m_S, "E0127", "'" + e->m_Text + "' is not generic; drop the type arguments", e->m_Span);
        return;
    }
    const size_t k_Want = k_Info.m_Operand == PointerOperand::None ? 1 : 2;
    if (e->m_Args.size() != k_Want)
    {
        FailNonthrowing(m_S, "E0127", e->m_Text + (k_Want == 1 ? "() takes no arguments" : "() takes one argument"),
                        e->m_Span);
        return;
    }
    const Type& pointee = *k_ReceiverType.m_Element;
    if (const auto k_Opaque = m_Program.m_Structures->find(pointee.m_Name);
        pointee.m_Form == Type::Form::Named && k_Opaque != m_Program.m_Structures->end() &&
        k_Opaque->second->m_COpaque && (k_Access || k_Info.m_Arithmetic))
    {
        // R6a.7 slice 3: a `c opaque` pointee has no size: no read / write / arithmetic.
        FailNonthrowing(m_S, "E0607",
                        "'" + e->m_Text + "' needs a sized pointee; c opaque type '" + k_Opaque->second->m_Name +
                            "' has no size or value",
                        e->m_Span);
        return;
    }
    if (PointerReadMethod(e->m_Text) && StoresBorrow(pointee))
    {
        FailNonthrowing(m_S, "E0102",
                        "'" + e->m_Text + "' copies `" + DisplayType(pointee) +
                            "` out of raw memory with no lifetime; a pointee holding a borrow cannot "
                            "be read; reborrow the pointee with `&*p` instead",
                        e->m_Span);
        return;
    }
    if (k_Info.m_Arithmetic && pointee == Type{"void"})
    {
        FailNonthrowing(m_S, "E0102",
                        std::string(k_Access ? "'" + e->m_Text + "' needs a sized pointee to access"
                                             : "pointer arithmetic needs a sized pointee") +
                            "; cast `void*` with cast<u8>() first",
                        e->m_Span);
        return;
    }
    switch (k_Info.m_Operand)
    {
    case PointerOperand::Count:
    case PointerOperand::Address:
        Expression(e->m_Args[1], Type{"usize"});
        break;
    case PointerOperand::Offset:
        Expression(e->m_Args[1], Type{"isize"});
        break;
    case PointerOperand::Origin:
        Expression(e->m_Args[1], Type::Compose(Type::Form::ConstPointer, pointee));
        break;
    case PointerOperand::Value:
        Expression(e->m_Args[1], pointee);
        break;
    case PointerOperand::None:
        break;
    }
    if (Aborted())
    {
        return;
    }
    auto methodType = PointerMethodType(k_ReceiverType, e->m_Text, e->m_TypeArgs.get());
    if (Aborted())
    {
        return;
    }
    if (!methodType)
    {
        if (e->m_Text == "cast")
        {
            FailNonthrowing(m_S, e->m_TypeArgs && e->m_TypeArgs->size() == 1 ? "E0102" : "E0127",
                            "cast takes one type argument: p.cast<U>()", e->m_Span);
            return;
        }
        FailNonthrowing(m_S, "E0102",
                        e->m_Text == "cast_mut"
                            ? "cast_mut() turns a `const T*` into `T*`; this pointer is already `T*`"
                            : "cast_const() turns a `T*` into `const T*`; this pointer is already const",
                        e->m_Span);
        return;
    }
    e->m_Kind = Expr::Kind::PointerMethod;
    e->m_Type = *methodType;
    e->m_TypeArgs.reset();
    e->m_IsPlace = false;
}
// R6a.7 slice 3: the `c enum` a path prefix names (`Status`, `m::Status`), else null. No
// failure on a non-type prefix (`local.field`), so Name checking may ask first.
auto Checker::CEnumNamed(const std::string& name) -> const Structure*
{
    if (name.empty() || m_Scopes.HasLocalRoot(name))
    {
        return nullptr;
    }
    const Module* target = &m_Module;
    auto member = name;
    if (auto selected = FindModuleMember(m_Program, m_Unit, name))
    {
        target = selected->first;
        member = selected->second;
    }
    else if (name.find('.') != std::string::npos)
    {
        return nullptr;
    }
    const auto k_Found = m_Program.m_Structures->find(target->m_Name + '.' + member);
    if (k_Found == m_Program.m_Structures->end() || !k_Found->second->m_CEnum)
    {
        return nullptr;
    }
    return k_Found->second;
}
// The constant `E.member` (or `.member` against an expected E) of a c enum, else null.
auto Checker::CEnumMember(const std::string& text, ExpectedType expected)
    -> std::pair<const Structure*, const Structure::CEnumMember*>
{
    const auto k_Dot = text.find_last_of('.');
    if (k_Dot == std::string::npos)
    {
        return {};
    }
    const Structure* d = nullptr;
    if (k_Dot == 0)
    {
        if (expected)
        {
            if (const auto k_Found = m_Program.m_Structures->find(expected->m_Name);
                k_Found != m_Program.m_Structures->end() && k_Found->second->m_CEnum)
            {
                d = k_Found->second;
            }
        }
    }
    else
    {
        d = CEnumNamed(text.substr(0, k_Dot));
    }
    if (!d)
    {
        return {};
    }
    for (const auto& member : d->m_CEnumMembers)
    {
        if (member.m_Name == text.substr(k_Dot + 1))
        {
            return {d, &member};
        }
    }
    return {d, nullptr};
}
// The member's value as a checked literal of the representation (sign kept as a unary).
auto Checker::CEnumLiteral(const Structure::CEnumMember& member, Span span) -> E
{
    auto value = MakeExpr();
    value->m_Kind = Expr::Kind::Integer;
    value->m_Span = span;
    const bool k_Negative = member.m_Value.starts_with('-');
    value->m_Text = k_Negative ? member.m_Value.substr(1) : member.m_Value;
    if (!k_Negative)
    {
        return value;
    }
    auto unary = MakeExpr();
    unary->m_Kind = Expr::Kind::Unary;
    unary->m_Text = "-";
    unary->m_Span = span;
    unary->m_Args.push_back(std::move(value));
    return unary;
}
// `E.member` -> the identity "distinct_repr" over its literal (type E), like E.from_raw(v).
auto Checker::CEnumConstant(E& e, ExpectedType expected) -> bool
{
    const auto [k_D, k_Member] = CEnumMember(e->m_Text, expected);
    if (!k_D)
    {
        return false;
    }
    if (!k_Member)
    {
        FailNonthrowing(m_S, "E0100",
                        "c enum '" + k_D->m_Name + "' has no constant '" +
                            e->m_Text.substr(e->m_Text.find_last_of('.') + 1) + "'",
                        e->m_Span);
        return false;
    }
    if (k_D->m_ModuleName != m_Module.m_Name && !k_D->m_PublicSymbol)
    {
        FailNonthrowing(m_S, "E0111", "c enum '" + k_D->m_Name + "' is private", e->m_Span);
        return false;
    }
    auto literal = CEnumLiteral(*k_Member, e->m_Span);
    Expression(literal, k_D->m_Fields[0].m_Type);
    if (Aborted())
    {
        return false;
    }
    const auto k_Dot = e->m_Text.find_last_of('.');
    if (k_Dot == 0)
    {
        if (const auto k_Info = FindDeprecation(k_D->m_Annotations))
        {
            EmitDeprecationWarning(m_Program, m_Unit, m_S, e->m_Span, k_D->m_Name, *k_Info, k_D);
        }
    }
    e->m_Type = k_Dot == 0 ? *expected : ResolveType(m_Program, m_Unit, Type{e->m_Text.substr(0, k_Dot)}, e->m_Span);
    if (Aborted())
    {
        return false;
    }
    e->m_Kind = Expr::Kind::PointerMethod;
    e->m_Text = "distinct_repr";
    e->m_Args.clear();
    e->m_Args.push_back(std::move(literal));
    e->m_IsPlace = false;
    e->m_MutablePlace = false;
    return true;
}
// H3.1c (D-C63): `D.from_repr(t)` -> D and `d.repr()` -> T, the only conversions of a
// `distinct D: T`. Both become the identity Expr::Kind::PointerMethod "distinct_repr" (args =
// {operand}): D lowers to T, so lowering passes the value through.
// The type a `D.from_repr(..)` / `d.repr()` call has (hint), else nullopt.
// R6a.7 slice 3: a `c enum` also spells them `E.from_raw(t)` / `e.raw()` (spec 14); the
// suffix length of a builder call `D.from_repr` / `D.from_raw`, else 0 (raw = c enum only).
auto Checker::FromSuffix(std::string_view text, bool& raw) -> size_t
{
    static constexpr std::string_view k_Repr = ".from_repr";
    static constexpr std::string_view k_FromRaw = ".from_raw";
    raw = text.ends_with(k_FromRaw);
    return text.ends_with(k_Repr) ? k_Repr.size() : raw ? k_FromRaw.size() : 0;
}
auto Checker::ReadSuffix(std::string_view text, bool& raw) -> size_t
{
    static constexpr std::string_view k_Repr = ".repr";
    static constexpr std::string_view k_ReadRaw = ".raw";
    raw = text.ends_with(k_ReadRaw);
    return text.ends_with(k_Repr) ? k_Repr.size() : raw ? k_ReadRaw.size() : 0;
}
auto Checker::ConversionFits(const Structure* d, bool raw) -> bool
{
    return d && (!raw || d->m_CEnum);
}
// `S.b.raw()` / `S.b.repr()`: the call path is a c enum constant plus the read suffix, so
// the receiver is the constant, not a module alias (a local root is the usual receiver).
// RF1.j (F-013): a Call `E.v.m` / `q::E.v.m` whose `E.v` is a payload-less variant of a
// (non-generic) enum or a `c enum` member, and no function has that name.
auto Checker::PayloadlessVariantReceiver(const Expr& e) -> bool
{
    if (e.m_TypeArgs || m_Scopes.HasLocalRoot(e.m_Text) || m_Functions.contains(e.m_Text))
    {
        return false;
    }
    const auto k_Last = e.m_Text.find_last_of('.');
    if (k_Last == std::string::npos || k_Last == 0)
    {
        return false;
    }
    const auto k_Prefix = e.m_Text.substr(0, k_Last);
    const auto k_TagDot = k_Prefix.find_last_of('.');
    if (k_TagDot == std::string::npos || k_TagDot == 0)
    {
        return false;
    }
    size_t boundary = 0;
    for (size_t i = 0; i < e.m_ModuleSegments; ++i)
    {
        boundary = e.m_Text.find('.', boundary + (i == 0 ? 0 : 1));
    }
    if (e.m_ModuleSegments &&
        (m_Module.m_LanguageMode == LanguageMode::Beta2026 && e.m_TypeLevelPath ? k_TagDot < boundary || k_Last <= boundary
                                                                                : k_TagDot <= boundary))
    {
        return false; // `q::v.m`: the variant needs its enum
    }
    if (CEnumMember(k_Prefix, {}).first)
    {
        return true; // `vk::Bits.B.raw()`, `Bits.B.m()`
    }
    const auto* enumeration = EnumNamed(k_Prefix.substr(0, k_TagDot), e.m_Span);
    if (Aborted() || !enumeration || !enumeration->m_Generics.empty())
    {
        return false;
    }
    const auto k_Tag = k_Prefix.substr(k_TagDot + 1);
    return std::ranges::any_of(enumeration->m_Variants,
                               [&](const auto& v)
                               {
                                   return v.m_Name == k_Tag && v.m_Fields.empty() && !v.m_Inactive;
                               });
}
// Both `q::C.m(..)` and `C.m(..)` after an item import call m on the constant.
// Explicit arguments can belong to m, but a constant cannot take type arguments.
auto Checker::ImportedConstantReceiver(const Expr& e) -> bool
{
    const auto k_Last = e.m_Text.find_last_of('.');
    if (k_Last == std::string::npos || k_Last == 0 || e.m_TypeArgsOnType || e.m_OwnerTypeArgs ||
        m_Functions.contains(e.m_Text))
    {
        return false;
    }
    const auto k_Receiver = e.m_Text.substr(0, k_Last);
    if (!e.m_ModuleSegments)
    {
        const auto k_Item = m_Unit.m_ImportedSymbols.find(k_Receiver);
        return k_Item != m_Unit.m_ImportedSymbols.end() &&
               k_Item->second.m_Kind == Unit::ImportedSymbol::Kind::Constant && !m_Scopes.HasLocalRoot(e.m_Text) &&
               !StaticBoundParam(e.m_Text);
    }
    if (static_cast<size_t>(std::ranges::count(k_Receiver, '.')) != e.m_ModuleSegments)
    {
        return false; // The method must follow a dot, not another module separator.
    }
    const auto k_Selected = FindModuleMember(m_Program, m_Unit, k_Receiver);
    if (!k_Selected || !k_Selected->first->m_ConstantIndex || k_Selected->second.find('.') != std::string::npos)
    {
        return false;
    }
    return LookupConstantOrAbort(*k_Selected->first, k_Selected->second) != nullptr;
}
auto Checker::ConstantReceiver(const std::string& text) -> bool
{
    bool raw = false;
    const auto k_Suffix = ReadSuffix(text, raw);
    return k_Suffix && text.size() > k_Suffix && !m_Scopes.HasLocalRoot(text) &&
           CEnumMember(text.substr(0, text.size() - k_Suffix), {}).first;
}
auto Checker::DistinctConversionType(const Expr& e) -> std::optional<Type>
{
    bool raw = false;
    if (const auto k_From = FromSuffix(e.m_Text, raw);
        e.m_Kind == Expr::Kind::Call && !e.m_TypeArgs && !e.m_OwnerTypeArgs && k_From &&
        !m_Scopes.HasLocalRoot(e.m_Text) && !m_Functions.contains(e.m_Text))
    {
        Type d = ResolveType(m_Program, m_Unit, Type{e.m_Text.substr(0, e.m_Text.size() - k_From)}, e.m_Span);
        if (Aborted())
        {
            return std::nullopt;
        }
        if (ConversionFits(DistinctStructure(m_Program, d), raw))
        {
            return d;
        }
        if (raw && BackedEnumeration(m_Program, d))
        {
            return Type::Compose(Type::Form::Optional, d);
        }
        return std::nullopt;
    }
    std::optional<Type> receiver;
    if (const auto k_Repr = ReadSuffix(e.m_Text, raw);
        e.m_Kind == Expr::Kind::Call && e.m_Args.empty() && k_Repr &&
        (m_Scopes.HasLocalRoot(e.m_Text) || ConstantReceiver(e.m_Text) || (raw && PayloadlessVariantReceiver(e))))
    {
        if (Aborted())
        {
            return std::nullopt;
        }
        auto object = MakeExpr();
        object->m_Kind = Expr::Kind::Name;
        object->m_Text = e.m_Text.substr(0, e.m_Text.size() - k_Repr);
        object->m_ModuleSegments = e.m_ModuleSegments; // RF1.j `vk::E.V.raw()`
        object->m_TypeLevelPath = e.m_TypeLevelPath;
        object->m_Span = e.m_Span;
        receiver = HintUncached(object);
    }
    else if (e.m_Kind == Expr::Kind::MethodCall && (e.m_Text == "repr" || e.m_Text == "raw") && e.m_Args.size() == 1)
    {
        raw = e.m_Text == "raw";
        receiver = Hint(e.m_Args[0]);
    }
    if (Aborted() || !receiver)
    {
        return std::nullopt;
    }
    const Type k_RecvBase = receiver->Reference() ? *receiver->m_Element : *receiver;
    if (const auto* d = DistinctStructure(m_Program, k_RecvBase); ConversionFits(d, raw))
    {
        return d->m_Fields[0].m_Type;
    }
    if (raw)
    {
        if (const auto* backed = BackedEnumeration(m_Program, k_RecvBase))
        {
            return *backed->m_ReprType;
        }
    }
    return std::nullopt;
}
auto Checker::DistinctConversion(E& e) -> bool
{
    bool raw = false;
    if (const auto k_From = FromSuffix(e->m_Text, raw);
        e->m_Kind == Expr::Kind::Call && !e->m_TypeArgs && !e->m_OwnerTypeArgs && k_From &&
        !m_Scopes.HasLocalRoot(e->m_Text) && !m_Functions.contains(e->m_Text))
    {
        const Type k_D =
            ResolveType(m_Program, m_Unit, Type{e->m_Text.substr(0, e->m_Text.size() - k_From)}, e->m_Span);
        if (Aborted())
        {
            return false;
        }
        if (const auto* backed = raw ? BackedEnumeration(m_Program, k_D) : nullptr)
        {
            if (backed->m_ModuleName != m_Module.m_Name && !backed->m_PublicSymbol)
            {
                FailNonthrowing(m_S, "E0111", "enum '" + backed->m_Name + "' is private", e->m_Span);
                return false;
            }
            if (e->m_Args.size() != 1)
            {
                FailNonthrowing(m_S, "E0127", e->m_Text + " takes one " + DisplayType(*backed->m_ReprType) + " value",
                                e->m_Span);
                return false;
            }
            Expression(e->m_Args[0], *backed->m_ReprType);
            if (Aborted())
            {
                return false;
            }
            e->m_Type = Type::Compose(Type::Form::Optional, k_D);
            e->m_Kind = Expr::Kind::PointerMethod;
            e->m_Text = "enum_from_raw";
            e->m_CastType = k_D;
            e->m_IsPlace = false;
            return true;
        }
        const auto* target = DistinctStructure(m_Program, k_D);
        if (!ConversionFits(target, raw))
        {
            return false;
        }
        if (target->m_ModuleName != m_Module.m_Name && !target->m_PublicSymbol)
        {
            FailNonthrowing(m_S, "E0111", "distinct type '" + target->m_Name + "' is private", e->m_Span);
            return false;
        }
        if (e->m_Args.size() != 1)
        {
            FailNonthrowing(m_S, "E0127",
                            e->m_Text + " takes one " + DisplayType(target->m_Fields[0].m_Type) + " value", e->m_Span);
            return false;
        }
        Expression(e->m_Args[0], target->m_Fields[0].m_Type);
        if (Aborted())
        {
            return false;
        }
        e->m_Type = k_D;
    }
    else if (e->m_Kind == Expr::Kind::MethodCall && (e->m_Text == "repr" || e->m_Text == "raw") && !e->m_Args.empty())
    {
        const auto k_Receiver = Hint(e->m_Args[0]);
        if (Aborted() || !k_Receiver)
        {
            return false;
        }
        const Type k_RecvBase = k_Receiver->Reference() ? *k_Receiver->m_Element : *k_Receiver;
        if (e->m_Text == "raw")
        {
            if (const auto* backed = BackedEnumeration(m_Program, k_RecvBase))
            {
                if (e->m_Args.size() != 1)
                {
                    FailNonthrowing(m_S, "E0127", "raw() takes no arguments", e->m_Span);
                    return false;
                }
                Expression(e->m_Args[0]);
                if (Aborted())
                {
                    return false;
                }
                Dereference(e->m_Args[0]);
                if (Aborted())
                {
                    return false;
                }
                e->m_Type = *backed->m_ReprType;
                e->m_Kind = Expr::Kind::PointerMethod;
                e->m_Text = "distinct_repr";
                e->m_IsPlace = false;
                return true;
            }
        }
        const auto* target = DistinctStructure(m_Program, k_RecvBase);
        if (!ConversionFits(target, e->m_Text == "raw"))
        {
            return false;
        }
        if (e->m_Args.size() != 1)
        {
            FailNonthrowing(m_S, "E0127", e->m_Text + "() takes no arguments", e->m_Span);
            return false;
        }
        Expression(e->m_Args[0]); // a Copy value (the declaration requires a Copy T)
        if (Aborted())
        {
            return false;
        }
        Dereference(e->m_Args[0]);
        if (Aborted())
        {
            return false;
        }
        e->m_Type = target->m_Fields[0].m_Type;
    }
    else
    {
        return false;
    }
    e->m_Kind = Expr::Kind::PointerMethod;
    e->m_Text = "distinct_repr";
    e->m_IsPlace = false;
    return true;
}
// `X.eq(a, b)` may be a backed enum's static eq only when `X` can name a type: a module
// function (`slice::eq(..)`, member without a dot) is an ordinary call, and resolving its
// module alias as a type would fail E0100.
auto Checker::StaticEqCandidate(const E& e) -> bool
{
    if (!e->m_Text.ends_with(".eq") || e->m_Text.size() <= 3 || e->m_TypeArgs || e->m_OwnerTypeArgs ||
        m_Scopes.HasLocalRoot(e->m_Text) || m_Functions.contains(e->m_Text))
    {
        return false;
    }
    const auto k_Member = FindModuleMember(m_Program, m_Unit, e->m_Text);
    return !k_Member || k_Member->second.find('.') != std::string::npos;
}
auto Checker::BackedEnumEqMethod(E& e) -> bool
{
    const Enumeration* backed = nullptr;
    Type enumType;
    if (e->m_Kind == Expr::Kind::MethodCall && e->m_Text == "eq" && !e->m_Args.empty())
    {
        const auto k_Receiver = Hint(e->m_Args[0]);
        if (Aborted() || !k_Receiver)
        {
            return false;
        }
        Type base = *k_Receiver;
        while (base.Reference())
        {
            base = *base.m_Element;
        }
        backed = BackedEnumeration(m_Program, base);
        if (!backed || EnumMethod(base, "eq", e->m_Span) || Aborted() || ImplMethod(base, "eq", e->m_Span, true) ||
            Aborted())
        {
            return false;
        }
        enumType = base;
        if (e->m_Args.size() != 2)
        {
            FailNonthrowing(m_S, "E0127", "eq() takes one &" + DisplayType(enumType) + " argument", e->m_Span);
            return false;
        }
        Expression(e->m_Args[0]);
        if (Aborted())
        {
            return false;
        }
        Dereference(e->m_Args[0]);
        if (Aborted())
        {
            return false;
        }
        Coerce(e->m_Args[0], enumType);
        if (Aborted())
        {
            return false;
        }
        Expression(e->m_Args[1], Type::Compose(Type::Form::SharedReference, enumType));
        if (Aborted())
        {
            return false;
        }
        if (!e->m_Args[1]->m_Type.Reference())
        {
            FailNonthrowing(m_S, "E0102", "eq() argument must be &" + DisplayType(enumType), e->m_Args[1]->m_Span);
            return false;
        }
        Dereference(e->m_Args[1]);
        if (Aborted())
        {
            return false;
        }
        Coerce(e->m_Args[1], enumType);
        if (Aborted())
        {
            return false;
        }
    }
    else if (e->m_Kind == Expr::Kind::Call && StaticEqCandidate(e))
    {
        const Type k_D = ResolveType(m_Program, m_Unit, Type{e->m_Text.substr(0, e->m_Text.size() - 3)}, e->m_Span);
        if (Aborted())
        {
            return false;
        }
        backed = BackedEnumeration(m_Program, k_D);
        if (!backed || EnumMethod(k_D, "eq", e->m_Span) || Aborted() || ImplMethod(k_D, "eq", e->m_Span, true) ||
            Aborted())
        {
            return false;
        }
        enumType = k_D;
        if (backed->m_ModuleName != m_Module.m_Name && !backed->m_PublicSymbol)
        {
            FailNonthrowing(m_S, "E0111", "enum '" + backed->m_Name + "' is private", e->m_Span);
            return false;
        }
        if (e->m_Args.size() != 2)
        {
            FailNonthrowing(m_S, "E0127", e->m_Text + " takes two &" + DisplayType(enumType) + " arguments", e->m_Span);
            return false;
        }
        for (auto& arg : e->m_Args)
        {
            Expression(arg, Type::Compose(Type::Form::SharedReference, enumType));
            if (Aborted())
            {
                return false;
            }
            if (!arg->m_Type.Reference())
            {
                FailNonthrowing(m_S, "E0102", e->m_Text + " expects &" + DisplayType(enumType), arg->m_Span);
                return false;
            }
            Dereference(arg);
            if (Aborted())
            {
                return false;
            }
            Coerce(arg, enumType);
            if (Aborted())
            {
                return false;
            }
        }
    }
    else
    {
        return false;
    }
    for (auto& arg : e->m_Args)
    {
        auto wrapped = MakeExpr();
        wrapped->m_Kind = Expr::Kind::PointerMethod;
        wrapped->m_Text = "distinct_repr";
        wrapped->m_Span = arg->m_Span;
        wrapped->m_Type = *backed->m_ReprType;
        wrapped->m_Args.push_back(std::move(arg));
        arg = std::move(wrapped);
    }
    e->m_Kind = Expr::Kind::Binary;
    e->m_Text = "==";
    e->m_Type = Type{"bool"};
    e->m_IsPlace = false;
    return true;
}

} // namespace Agni
