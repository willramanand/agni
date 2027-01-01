#include "sema/CheckerInternal.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Agni
{

// H3.2a (history.md#layout-control "Packed", spec section 15 rule 2): a reference promises its
// type's alignment, which a packed field place may not have.
auto Checker::NaturalAlignment(const Type& type) -> uint64_t
{
    std::set<std::string> open;
    const auto k_Laid = LayoutType(type, open);
    if (Aborted())
    {
        return 1;
    }
    return k_Laid ? m_LayoutTypes.Alignment(*k_Laid) : 1;
}
// H3.3a (history.md#layout-control "Bitfields", L18): a constant written to a
// `@layout::bits(W)` field must fit W bits (run-time values: P0004 in lowering).
void Checker::BitConstant(uint64_t width, const Type& field, const Expr& value)
{
    if (width == 0 || !value.m_Constant || !field.Integer() || width >= static_cast<uint64_t>(field.Bits()))
    {
        return;
    }
    const bool k_IsSigned = field.SignedInt();
    using UWide = Agni::UnsignedWide;
    const Wide k_Low = k_IsSigned ? -static_cast<Wide>(UWide{1} << (width - 1U)) : Wide{0};
    const Wide k_High =
        k_IsSigned ? static_cast<Wide>((UWide{1} << (width - 1U)) - 1U) : static_cast<Wide>((UWide{1} << width) - 1U);
    if (*value.m_Constant < k_Low || *value.m_Constant > k_High)
    {
        FailNonthrowing(m_S, "E0842",
                        "constant " + WideDecimal(*value.m_Constant) + " does not fit bitfield " + field.m_Name +
                            " bits(" + std::to_string(width) + ") (range " + WideDecimal(k_Low) + " to " +
                            WideDecimal(k_High) + ")",
                        value.m_Span);
        return;
    }
}
// H3.3a (L19): a bitfield shares its storage unit's bytes, so it has no address.
void Checker::RefuseBitfieldBorrow(const Expr& place, const std::string& what)
{
    if (place.m_BitWidth != 0)
    {
        FailNonthrowing(m_S, "E0833",
                        "cannot take " + what + " of bitfield '" + place.m_Text +
                            "': it has no address of its own; copy the field out (`let v = s." + place.m_Text + ";`)",
                        place.m_Span);
        return;
    }
}
void Checker::RefusePackedBorrow(const Expr& place, const std::string& what)
{
    RefuseBitfieldBorrow(place, what);
    if (Aborted() || place.m_PackedAlign == 0)
    {
        return;
    }
    const std::string k_Name = place.m_Kind == Expr::Kind::Member ? "field '" + place.m_Text + "'" : "place";
    const uint64_t k_Align = NaturalAlignment(place.m_Type);
    if (Aborted())
    {
        return;
    }
    FailNonthrowing(m_S, "E0833",
                    "cannot borrow packed " + k_Name + " for " + what + ": its type needs alignment " +
                        std::to_string(k_Align) + ", the packed place has " + std::to_string(place.m_PackedAlign) +
                        "; copy the field out (`let v = s.f;`) or use `&raw`",
                    place.m_Span);
}
void Checker::Receiver(E& e, const Type& expected)
{
    if (expected.m_Form == Type::Form::Owner)
    {
        Coerce(e, expected);
        return;
    }
    if (IsOwnedInterfaceType(e->m_Type) && expected.InterfaceReference() && *e->m_Type.m_Element == *expected.m_Element)
    {
        if (expected.m_Form == Type::Form::MutableReference && e->m_IsPlace && !e->m_MutablePlace && !MutableIndex(*e))
        {
            if (Aborted())
            {
                return;
            }
            const bool k_SharedSelf = [&]()
            {
                if (m_Module.m_LanguageMode != LanguageMode::Beta2026 || !m_CurrentFunction ||
                    m_CurrentFunction->m_WrittenReceiverMode != Function::WrittenReceiverMode::Shared)
                {
                    return false;
                }
                const Expr* cur = e.Get();
                while (cur &&
                       (cur->m_Kind == Expr::Kind::Member || cur->m_Kind == Expr::Kind::Index ||
                        cur->m_Kind == Expr::Kind::Dereference) &&
                       !cur->m_Args.empty())
                {
                    cur = cur->m_Args[0].Get();
                }
                return cur && cur->m_Kind == Expr::Kind::Name &&
                       (cur->m_Text == "self" || cur->m_Text.starts_with("self."));
            }();
            FailNonthrowing(m_S, "E0104",
                            k_SharedSelf
                                ? "exclusive receiver borrow requires a mutable place; declare this method 'mut fn' "
                                  "to mutate 'self'"
                                : "exclusive receiver borrow requires a mutable place",
                            e->m_Span);
            return;
        }
        if (Aborted())
        {
            return;
        }
        if (!e->m_IsPlace)
        {
            auto temporary = MakeExpr();
            temporary->m_Kind = Expr::Kind::Temporary;
            temporary->m_Span = e->m_Span;
            temporary->m_Type = e->m_Type;
            temporary->m_Symbol = m_Symbols.FreshId(temporary->m_Span);
            if (Aborted() || temporary->m_Symbol < 0)
            {
                return;
            }
            temporary->m_IsPlace = temporary->m_MutablePlace = true;
            temporary->m_Args.push_back(std::move(e));
            e = std::move(temporary);
        }
        auto borrow = MakeExpr();
        borrow->m_Kind = Expr::Kind::Borrow;
        borrow->m_Autoref = true;
        borrow->m_Text = expected.m_Form == Type::Form::MutableReference ? "&mut" : "&";
        borrow->m_Span = e->m_Span;
        borrow->m_Type = Type::Compose(expected.m_Form, e->m_Type);
        borrow->m_Args.push_back(std::move(e));
        e = std::move(borrow);
        Coerce(e, expected);
        return;
    }
    if (e->m_Type.m_Form == Type::Form::Owner)
    {
        Dereference(e);
        if (Aborted())
        {
            return;
        }
    }
    if (!expected.Reference())
    {
        RawValueCheck(*e);
        if (Aborted())
        {
            return;
        }
        Dereference(e);
        if (Aborted())
        {
            return;
        }
        Coerce(e, expected);
        return;
    }
    if (e->m_Type == expected)
    {
        return;
    }
    if (e->m_Type.Reference() && e->m_Type != *expected.m_Element)
    {
        if (expected.m_Form == Type::Form::MutableReference && e->m_Type.m_Form != Type::Form::MutableReference)
        {
            FailNonthrowing(m_S, "E0102", "a shared receiver cannot provide exclusive access", e->m_Span);
            return;
        }
        Dereference(e);
        if (Aborted())
        {
            return;
        }
    }
    // R5c.1: a sized array receiver of a sealed view method auto-views (`xs.reverse()` is
    // `(&mut xs).reverse()`): borrow the array, then coerce the borrow to the view.
    const auto& want = *expected.m_Element;
    const bool k_AutoView = want.m_Form == Type::Form::Array && want.m_Length == Type::k_Unsized &&
                            e->m_Type.m_Form == Type::Form::Array && e->m_Type.m_Length != Type::k_Unsized &&
                            *e->m_Type.m_Element == *want.m_Element;
    if (e->m_Type != want && !k_AutoView)
    {
        FailNonthrowing(m_S, "E0102", "receiver type does not match its method", e->m_Span);
        return;
    }
    if (!e->m_IsPlace)
    {
        auto temporary = MakeExpr();
        temporary->m_Kind = Expr::Kind::Temporary;
        temporary->m_Span = e->m_Span;
        temporary->m_Type = e->m_Type;
        temporary->m_Symbol = m_Symbols.FreshId(temporary->m_Span);
        if (Aborted() || temporary->m_Symbol < 0)
        {
            return;
        }
        temporary->m_IsPlace = temporary->m_MutablePlace = true;
        temporary->m_Args.push_back(std::move(e));
        e = std::move(temporary);
    }
    if (expected.m_Form == Type::Form::MutableReference && !e->m_MutablePlace && !MutableIndex(*e))
    {
        if (Aborted())
        {
            return;
        }
        const bool k_SharedSelf = [&]()
        {
            if (m_Module.m_LanguageMode != LanguageMode::Beta2026 || !m_CurrentFunction ||
                m_CurrentFunction->m_WrittenReceiverMode != Function::WrittenReceiverMode::Shared)
            {
                return false;
            }
            const Expr* cur = e.Get();
            while (cur &&
                   (cur->m_Kind == Expr::Kind::Member || cur->m_Kind == Expr::Kind::Index ||
                    cur->m_Kind == Expr::Kind::Dereference) &&
                   !cur->m_Args.empty())
            {
                cur = cur->m_Args[0].Get();
            }
            return cur && cur->m_Kind == Expr::Kind::Name &&
                   (cur->m_Text == "self" || cur->m_Text.starts_with("self."));
        }();
        FailNonthrowing(m_S, "E0104",
                        k_SharedSelf
                            ? "exclusive receiver borrow requires a mutable place; declare this method 'mut fn' to "
                              "mutate 'self'"
                            : "exclusive receiver borrow requires a mutable place",
                        e->m_Span);
        return;
    }
    if (Aborted())
    {
        return;
    }
    RefusePackedBorrow(*e, "the method receiver");
    if (Aborted())
    {
        return;
    }
    auto borrow = MakeExpr();
    borrow->m_Kind = Expr::Kind::Borrow;
    borrow->m_Autoref = true;
    borrow->m_Type = k_AutoView ? Type::Compose(expected.m_Form, e->m_Type) : expected;
    borrow->m_Span = e->m_Span;
    borrow->m_Text = expected.m_Form == Type::Form::MutableReference ? "&mut" : "&";
    borrow->m_Args.push_back(std::move(e));
    e = std::move(borrow);
    if (k_AutoView)
    {
        Expression(e, expected);
    }
}
// SA.6 slice 3 (D-C296): an `@runtime::builtin` fn has no body and no symbol; the compiler
// binds only a direct call (memory_intrinsic). A fn value or any other reference is refused.
void Checker::RefuseBuiltinReference(const Function& f, Span span)
{
    if (f.m_Builtin)
    {
        FailNonthrowing(m_S, "E0102",
                        "'" + f.m_Name +
                            "' is a compiler-provided operation (@runtime::builtin): call it "
                            "directly, it cannot be used as a function value",
                        span);
        return;
    }
}
// R4d d2 (spec 11 Function pointers): a non-local name that names a function (not a
// constant) in a value position, else nullptr. Leaves every other name to lookup().
auto Checker::NamedFunctionValue(const std::string& name, Span span) -> Function*
{
    if (m_Scopes.HasLocalRoot(name))
    {
        return nullptr;
    }
    if (name.find('.') == std::string::npos)
    {
        if (!m_Functions.contains(name))
        {
            const auto* symbol = FindImportedSymbol(m_Unit, name);
            if (!symbol || symbol->m_Kind != Unit::ImportedSymbol::Kind::Function)
            {
                return nullptr;
            }
        }
        return FindFunction(name, span);
    }
    if (m_Functions.contains(name))
    {
        return FindFunction(name, span); // `Type.method` of this module
    }
    auto [target, member] = Qualified(name, span);
    if (Aborted() || !target)
    {
        return nullptr;
    }
    if (LookupConstantOrAbort(*target, member) || member.find('.') != std::string::npos)
    {
        return nullptr;
    }
    for (const auto& f : target->m_Functions)
    {
        if (f.m_Name == member)
        {
            return FindFunction(name, span);
        }
    }
    return nullptr;
}
// D-C369 (H6.1b): a generic fn named with explicit type args (`f<u32>`, `Box<u8>.cb`) as
// a value: the args bind as for a call with no arguments (generic_call records the
// instance and its link name; bounds, arity and inference errors are the call's), and the
// pointer type is the substituted signature.
auto Checker::GenericFunctionValue(E& e, const Function& f) -> Type
{
    GenericCall(e, f, std::nullopt, false);
    if (Aborted())
    {
        return Type{};
    }
    Bindings bound;
    if (e->m_InstanceCall)
    {
        for (const auto& argument : e->m_InstanceCall->m_Args)
        {
            bound.emplace_back(argument);
        }
    }
    bound.resize(f.m_Generics.size());
    return FunctionPointerOf(f, e->m_Span, &bound);
}
// The `fn(..)` pointer type of `f` (E0901 for the forms a pointer cannot carry yet);
// `bound` = a generic fn's instance args (D-C369).
auto Checker::FunctionPointerOf(const Function& f, Span span, const Bindings* bound) -> Type
{
    TargetFeatureUse(f, span, "the address of");
    if (Aborted())
    {
        return Type{};
    }
    if (!f.m_Generics.empty() && !bound)
    {
        FailNonthrowing(m_S, "E0901",
                        "a generic function cannot become a function pointer yet; wrap one instance "
                        "in a non-generic fn",
                        span);
        return Type{};
    }
    // R6a.7: an `extern C fn` is unsafe to call, but its address is a plain value (calls
    // through any `extern C fn(..)` pointer need `unsafe`, D-C239). A body-form
    // `extern <abi> unsafe fn` (H6.1) is the same: its pointer type is an `extern` one.
    if ((f.m_UnsafeFunction && f.m_CAbi != Function::CAbi::Extern && f.m_CAbi != Function::CAbi::Local) ||
        f.m_DynInterface || f.m_BoundInterface || !f.m_DestructorTarget.empty() || f.m_Test || f.m_Bench)
    {
        FailNonthrowing(m_S, "E0901", "function '" + f.m_Name + "' cannot become a function pointer", span);
        return Type{};
    }
    if (std::ranges::find(f.m_ReplacesParameters, true) != f.m_ReplacesParameters.end())
    {
        FailNonthrowing(m_S, "E0901", "a function with replaced parameters cannot become a function pointer yet", span);
        return Type{};
    }
    // R4-5 (D1025): a container store's callee keeps loans only because every caller places
    // them (store_call); a call through a pointer carries no store plan, so the pointer
    // would store a loan nobody tracks.
    if (f.m_StoreInto && std::ranges::any_of(*f.m_StoreInto,
                                             [](const StoreInto& entry)
                                             {
                                                 return entry.m_Whole;
                                             }))
    {
        auto diagnostic = DiagnosticRules::Error(
            m_S, DiagnosticRules::k_PointerStore, span,
            "function '" + f.m_Name +
                "' may store a borrowed argument into a parameter, which a function "
                "pointer cannot track yet; call it directly",
            "take-function-pointer", "Use a direct call so the checker can track where borrowed arguments are stored.");
        const auto* owner = FindDeclarationOwner(m_Program, f);
        const auto k_At = DiagnosticRules::Signature(f);
        if (diagnostic.m_Facts && owner && owner->m_Source && k_At.m_Start < k_At.m_End &&
            k_At.m_End <= owner->m_Source->m_Text.size())
        {
            diagnostic.m_Facts->m_Origin.push_back(
                {"contract", owner->m_Source->Locate(k_At), "this function may store a borrowed argument"});
        }
        RecordStop(m_S, std::move(diagnostic));
        return Type{};
    }
    Type returned = f.m_Result;
    if (bound)
    {
        if (f.m_AsyncFunction)
        {
            std::vector<Type> iargs;
            iargs.reserve(bound->size());
            for (const auto& b : *bound)
            {
                iargs.push_back(b.value_or(Type{}));
            }
            returned = InstantiateAsyncOperation(m_Program, m_Unit, m_S, f, iargs, span);
        }
        else
        {
            returned = Substitute(f, f.m_Result, *bound);
        }
    }
    else if (f.m_AsyncFunction)
    {
        returned = EnsureAsyncOperation(m_Program, m_Unit, m_S, f);
    }
    if (Aborted())
    {
        return Type{};
    }
    if (returned.ContainsBorrow() || f.m_BorrowSource)
    {
        FailNonthrowing(m_S, "E0901",
                        "a function pointer returning a borrow is not implemented; call it directly or handle the "
                        "value with `match`",
                        span);
        return Type{};
    }
    std::vector<Type> params;
    params.reserve(f.m_Parameters.size());
    for (const auto& p : f.m_Parameters)
    {
        params.push_back(bound ? Substitute(f, p.m_Type, *bound) : p.m_Type);
        if (Aborted())
        {
            return Type{};
        }
    }
    // R6a.7: a C-convention fn is an `extern C fn(A): R` (a native `fn(A): R` call would
    // use the Agni signature lowering: sret / aggregates differ).
    return Type::FunctionPointer(std::move(params), returned, f.m_CAbi != Function::CAbi::None, f.m_CVariadic, f.m_Abi);
}
// A Fn-family bound erases the closure's 'from' clause. The generic body must
// hold every possible input until the result dies. Slot zero is the callee,
// including when an instance will call through a borrowed closure.
void Checker::CheckClosureBoundCall(E& e, const Type& sig, bool lending)
{
    for (size_t i = 0; i < sig.m_Params->size(); ++i)
    {
        Expression(e->m_Args[i + 1], (*sig.m_Params)[i]);
        if (Aborted())
        {
            return;
        }
    }
    e->m_Type = *sig.m_Element;
    e->m_LinkName = std::string(k_ClosureBoundCall);
    e->m_DynSlot = Expr::k_FnPointerSlot;
    // Even a void call can store one input into another. Do not infer
    // store_result here: a concrete closure could return a reference into
    // the destination itself, not just the loans carried by its value.
    e->m_StoreInto = BuildStorePlan(m_Program, *m_CurrentFunction, &sig);
    if (!e->m_Type.ContainsBorrow())
    {
        return;
    }
    e->m_MovesOpaqueInputs = e->m_Type.BorrowParameter() && !e->m_Type.Copyable() && !sig.m_Params->empty() &&
                             std::all_of(e->m_Args.begin() + 1, e->m_Args.end(),
                                         [&](const auto& arg)
                                         {
                                             return arg->m_Kind == Expr::Kind::Move && arg->m_Type == e->m_Type;
                                         });
    bool exclusive = false;
    std::vector<size_t> more;
    if (lending && !e->m_Args.empty() && e->m_Args[0]->m_Type.ContainsBorrow())
    {
        exclusive = e->m_Args[0]->m_Type.ContainsMutableBorrow();
        e->m_BorrowSource = 0;
    }
    for (size_t i = 0; i < sig.m_Params->size(); ++i)
    {
        if ((*sig.m_Params)[i].ContainsBorrow())
        {
            exclusive = exclusive || (*sig.m_Params)[i].ContainsMutableBorrow();
            if (e->m_BorrowSource)
            {
                more.push_back(i + 1);
            }
            else
            {
                e->m_BorrowSource = i + 1;
            }
        }
    }
    if (!more.empty())
    {
        e->m_BorrowSourcesMore = std::make_shared<const std::vector<size_t>>(std::move(more));
    }
    if (!e->m_BorrowSource && !StaticTextResult(e->m_Type))
    {
        RecordStop(m_S,
                   DiagnosticRules::Error(m_S, DiagnosticRules::k_BorrowMissingInput, e->m_Span,
                                          "a returned borrow requires a borrowed input", "call",
                                          "Return an owned value or borrow from an input that lives long enough."));
        return;
    }
    if (e->m_Type.ContainsMutableBorrow() && !exclusive)
    {
        std::string place;
        Span contractSpan{};
        if (e->m_BorrowSource && *e->m_BorrowSource < e->m_Args.size() && e->m_Args[*e->m_BorrowSource])
        {
            const auto& bsArg = *e->m_Args[*e->m_BorrowSource];
            if (bsArg.m_Kind == Expr::Kind::Name)
            {
                place = bsArg.m_Text;
            }
            contractSpan = bsArg.m_Span;
        }
        auto diagnostic =
            DiagnosticRules::Error(m_S, DiagnosticRules::k_BorrowExclusiveInput, e->m_Span,
                                   "a mutable returned borrow requires an exclusive input", "call",
                                   "Return a shared view for read-only access or borrow from an exclusive input.");
        if (diagnostic.m_Facts)
        {
            diagnostic.m_Facts->m_Place = std::move(place);
            if (contractSpan.m_Start < contractSpan.m_End && contractSpan.m_End <= m_S.m_Text.size())
            {
                diagnostic.m_Facts->m_Origin.push_back(
                    {"contract", m_S.Locate(contractSpan), "the result borrows from this input"});
            }
        }
        RecordStop(m_S, std::move(diagnostic));
        return;
    }
}
// R4d d2: `f(x)` through a local fn pointer, `(e)(x)` / `a[i](x)` (parser: text "", args[0]
// = the callee). False for every other call. `callee_checked`: args[0] is checked already
// (CI.3: the Member a `v.f(x)` call through a fn-pointer field made).
auto Checker::FnPointerCall(E& e, bool calleeChecked) -> bool
{
    if (e->m_Kind != Expr::Kind::Call)
    {
        return false;
    }
    if (!e->m_Text.empty())
    {
        if (e->m_Text.find('.') != std::string::npos || !m_Scopes.HasLocalRoot(e->m_Text))
        {
            return false;
        }
        auto callee = MakeExpr();
        callee->m_Kind = Expr::Kind::Name;
        callee->m_Text = e->m_Text;
        callee->m_Span = {e->m_Span.m_Start, e->m_Span.m_Start + e->m_Text.size()};
        e->m_Args.insert(e->m_Args.begin(), std::move(callee));
        e->m_Text.clear();
    }
    if (!calleeChecked)
    {
        Expression(e->m_Args[0]);
        if (Aborted())
        {
            return false;
        }
    }
    // L1442: `h(x)` on `h: &own Fn(..)` / `&mut own FnMut(..)` calls `(*h)(x)`.
    // R4-5 slice 3b (finding 4): `r(x)` on `r: &mut C` / `&C` of a closure type C (an
    // `arena.create(fn ..)` result) calls `(*r)(x)`: the closure-value call below.
    const auto k_ClosureReferent = [&](const Type& held)
    {
        if ((!held.Reference() && held.m_Form != Type::Form::Owner) || !held.m_Element ||
            held.m_Element->m_Form != Type::Form::Named || held.m_Element->FnPointer())
        {
            return false;
        }
        const auto k_Found = m_Program.m_Structures->find(held.m_Element->m_Name.Str());
        return k_Found != m_Program.m_Structures->end() && k_Found->second->m_Closure;
    };
    const auto k_UnwrapCallableRefs = [&]()
    {
        for (;;)
        {
            const Type& held = e->m_Args[0]->m_Type;
            if ((!held.Reference() && held.m_Form != Type::Form::Owner) || !held.m_Element)
            {
                break;
            }
            if (held.InterfaceReference() && held.m_Element->FnInterface())
            {
                break;
            }
            if (held.Reference() && FnBounded(*held.m_Element))
            {
                break;
            }
            const Type& elem = *held.m_Element;
            const bool k_ShouldDeref = elem.FnPointer() || elem.OwnedClosure() || k_ClosureReferent(held) ||
                                       elem.Reference() || elem.m_Form == Type::Form::Owner ||
                                       (elem.InterfaceReference() && elem.m_Element && elem.m_Element->FnInterface()) ||
                                       FnBounded(elem) != nullptr;
            if (!k_ShouldDeref)
            {
                break;
            }
            auto dereference = MakeExpr();
            dereference->m_Kind = Expr::Kind::Dereference;
            dereference->m_Span = e->m_Args[0]->m_Span;
            dereference->m_Type = elem;
            dereference->m_IsPlace = true;
            dereference->m_MutablePlace =
                (held.m_Form == Type::Form::MutableReference && !ThroughShared(*e->m_Args[0])) ||
                (held.m_Form == Type::Form::Owner && e->m_Args[0]->m_MutablePlace);
            dereference->m_Args.push_back(std::move(e->m_Args[0]));
            e->m_Args[0] = std::move(dereference);
        }
    };
    const auto k_IsCallableNow = [&](const Type& p)
    {
        if (FnBounded(p) || p.OwnedClosure() || p.FnPointer() || (p.InterfaceReference() && p.m_Element->FnInterface()))
        {
            return true;
        }
        if (!p.FnPointer() && p.m_Form == Type::Form::Named)
        {
            if (const auto k_F = m_Program.m_Structures->find(p.m_Name.Str());
                k_F != m_Program.m_Structures->end() && k_F->second->m_Closure)
            {
                return true;
            }
        }
        return false;
    };
    k_UnwrapCallableRefs();
    for (size_t derefSteps = 0; !k_IsCallableNow(e->m_Args[0]->m_Type) && derefSteps < k_MaxDerefSteps; ++derefSteps)
    {
        if (!TryDerefStep(e->m_Args[0], e->m_Span))
        {
            if (Aborted())
            {
                return false;
            }
            break;
        }
        k_UnwrapCallableRefs();
    }
    const Type k_Pointer = e->m_Args[0]->m_Type;
    // R4d d3 slice 2 (D747): `f(a)` on `f: F` with `F: Fn(A): R` passes `&f` (`&mut f`
    // for FnMut) as the callee; each instance turns it into a direct call of the closure
    // type's fn (or a call through a `fn(A): R` argument), see Instantiator::clone.
    if (const auto* bound = FnBounded(k_Pointer))
    {
        if (e->m_Args[0]->m_Kind != Expr::Kind::Name && !e->m_Args[0]->m_IsPlace)
        {
            FailNonthrowing(m_S, "E0901", "calling a closure parameter needs its name (`f(x)`); bind it first",
                            e->m_Args[0]->m_Span);
            return false;
        }
        const auto& sig = *bound->m_FnSignature;
        if (e->m_Args[0]->m_Kind != Expr::Kind::Name)
        {
            // d4 slice 4 (D756): a captured `f` (`$env.f` / `*$env.f` inside a closure):
            // wrap the checked place as the Name path's Borrow / Move comes out.
            auto view = MakeExpr();
            view->m_Span = e->m_Args[0]->m_Span;
            if (bound->m_FnBoundOnce)
            {
                view->m_Kind = Expr::Kind::Move;
                view->m_Text = "move";
                view->m_Type = k_Pointer;
                RecordPartialMove(*e->m_Args[0]);
                if (Aborted())
                {
                    return false;
                }
            }
            else
            {
                view->m_Kind = Expr::Kind::Borrow;
                view->m_Text = bound->m_FnBoundMutable ? "&mut" : "&";
                if (bound->m_FnBoundMutable && !e->m_Args[0]->m_MutablePlace)
                {
                    FailNonthrowing(m_S, "E0104", "an exclusive borrow requires a mutable place", view->m_Span);
                    return false;
                }
                view->m_Type = Type::Compose(
                    bound->m_FnBoundMutable ? Type::Form::MutableReference : Type::Form::SharedReference, k_Pointer);
            }
            view->m_Args.push_back(std::move(e->m_Args[0]));
            e->m_Args[0] = std::move(view);
        }
        if (!sig.m_Params->empty() && m_Program.IsLangItem(LangItem::Caller, sig.m_Params->back()) &&
            e->m_Args.size() == sig.m_Params->size())
        {
            e->m_Args.push_back(MakeCaller(e->m_Span, sig.m_Params->back()));
        }
        if (e->m_Args.size() - 1 != sig.m_Params->size())
        {
            FailNonthrowing(m_S, "E0102",
                            "wrong argument count for closure '" + e->m_Args[0]->m_Text + "': expected " +
                                std::to_string(sig.m_Params->size()) + ", found " +
                                std::to_string(e->m_Args.size() - 1),
                            e->m_Span);
            return false;
        }
        if (e->m_Args[0]->m_Kind == Expr::Kind::Name)
        {
            auto name = MakeExpr();
            name->m_Kind = Expr::Kind::Name;
            name->m_Text = e->m_Args[0]->m_Text;
            name->m_Span = e->m_Args[0]->m_Span;
            auto borrow = MakeExpr();
            // d4 slice 2 (D752): an FnOnce-bounded `f` is passed by value (`move f`).
            borrow->m_Kind = bound->m_FnBoundOnce ? Expr::Kind::Move : Expr::Kind::Borrow;
            borrow->m_Text = bound->m_FnBoundOnce ? "move" : bound->m_FnBoundMutable ? "&mut" : "&";
            borrow->m_Span = e->m_Args[0]->m_Span;
            borrow->m_Args.push_back(std::move(name));
            e->m_Args[0] = std::move(borrow);
            Expression(e->m_Args[0]);
            if (Aborted())
            {
                return false;
            }
        }
        CheckClosureBoundCall(e, sig, bound->m_FnBoundLending);
        return !Aborted();
    }
    // R4d d3: calling a closure value calls its fn with `&v` (Fn) / `&mut v` (FnMut).
    if (const auto k_Found = m_Program.m_Structures->find(k_Pointer.m_Name.Str());
        !k_Pointer.FnPointer() && k_Pointer.m_Form == Type::Form::Named && k_Found != m_Program.m_Structures->end() &&
        k_Found->second->m_Closure)
    {
        auto borrow = MakeExpr();
        // d4 (D751): an FnOnce closure is passed by value: the call consumes it.
        borrow->m_Kind = k_Found->second->m_ClosureOnce ? Expr::Kind::Move : Expr::Kind::Borrow;
        borrow->m_Text = k_Found->second->m_ClosureOnce ? "move" : k_Found->second->m_ClosureMutable ? "&mut" : "&";
        borrow->m_Span = e->m_Args[0]->m_Span;
        borrow->m_Args.push_back(std::move(e->m_Args[0]));
        e->m_Args[0] = std::move(borrow);
        e->m_Text = k_Found->second->m_Closure->m_Name;
        // d3 slice 7 (D755): a generic closure fn takes the env instance's args explicitly
        // (a parameter used by no capture or param could not be inferred).
        if (k_Found->second->m_InstanceOf && !k_Found->second->m_Closure->m_Generics.empty())
        {
            auto args = std::make_shared<TypeArguments>();
            for (const auto& a : k_Found->second->m_InstanceArgs)
            {
                args->push_back({a.m_Form == Type::Form::Parameter ? Type{a.m_Name.Str()} : a, nullptr, e->m_Span});
            }
            e->m_TypeArgs = std::move(args);
            e->m_TypeArgsOnType = false;
        }
        return false;
    }
    // R4d d3 slice 3 (D748): `f(a)` on `f: &F` / `&mut F` (F Fn-bounded) passes `f` itself
    // as the env reference (FnMut needs `&mut F`); instances lower it like the by-value
    // bound call (Instantiator::closure_call).
    if (const auto* bound = k_Pointer.Reference() && k_Pointer.m_Element ? FnBounded(*k_Pointer.m_Element) : nullptr)
    {
        if (bound->m_FnBoundOnce)
        {
            FailNonthrowing(m_S, "E0423",
                            "closure '" + Display(*k_Pointer.m_Element) +
                                "' is FnOnce: a call consumes it, so call it by value (`f: " +
                                Display(*k_Pointer.m_Element) + "`), not through a reference",
                            e->m_Args[0]->m_Span);
            return false;
        }
        if (bound->m_FnBoundMutable && k_Pointer.m_Form != Type::Form::MutableReference)
        {
            FailNonthrowing(m_S, "E0423",
                            "closure '" + Display(*k_Pointer.m_Element) + "' is FnMut: call it through `&mut " +
                                Display(*k_Pointer.m_Element) + "`",
                            e->m_Args[0]->m_Span);
            return false;
        }
        if (k_Pointer.m_Form == Type::Form::MutableReference && e->m_Args[0]->m_Kind != Expr::Kind::Name &&
            e->m_Args[0]->m_IsPlace)
        {
            // d4 slice 4 (D756): a captured `f: &mut F` (`$env.f`) reborrows as
            // `&mut *$env.f`, so the env keeps it for the next call.
            auto dereference = MakeExpr();
            dereference->m_Kind = Expr::Kind::Dereference;
            dereference->m_Span = e->m_Args[0]->m_Span;
            dereference->m_Type = *k_Pointer.m_Element;
            dereference->m_IsPlace = true;
            dereference->m_MutablePlace = true;
            dereference->m_Args.push_back(std::move(e->m_Args[0]));
            auto borrow = MakeExpr();
            borrow->m_Kind = Expr::Kind::Borrow;
            borrow->m_Text = "&mut";
            borrow->m_Span = dereference->m_Span;
            borrow->m_Type = k_Pointer;
            borrow->m_Args.push_back(std::move(dereference));
            e->m_Args[0] = std::move(borrow);
        }
        const auto& sig = *bound->m_FnSignature;
        if (e->m_Args.size() - 1 != sig.m_Params->size())
        {
            FailNonthrowing(m_S, "E0102",
                            "wrong argument count for closure call: expected " + std::to_string(sig.m_Params->size()) +
                                ", found " + std::to_string(e->m_Args.size() - 1),
                            e->m_Span);
            return false;
        }
        CheckClosureBoundCall(e, sig, bound->m_FnBoundLending);
        return !Aborted();
    }
    // R4d d4 slice 3 (D753): `f(a)` on `f: own Fn(..)` / `own FnMut(..)` calls through a
    // borrowed view of the fat owner (`&f` / `&mut f` cast to `&Fn` / `&mut FnMut`, same
    // {env, vtable}); `own FnOnce(..)` passes `move f` and the call frees the env after.
    if (k_Pointer.OwnedClosure())
    {
        const Type& sig = *k_Pointer.m_Element;
        if (!e->m_Args[0]->m_IsPlace)
        {
            FailNonthrowing(m_S, "E0901",
                            "calling an `own " + Display(sig) +
                                "` needs a place (`f(x)`); bind it "
                                "first",
                            e->m_Args[0]->m_Span);
            return false;
        }
        // The callee place is checked already: wrap it as the checker's own Borrow / Move
        // nodes would come out (a closure's `$env.f` capture included).
        auto view = MakeExpr();
        view->m_Span = e->m_Args[0]->m_Span;
        if (sig.FnInterfaceOnce())
        {
            view->m_Kind = Expr::Kind::Move;
            view->m_Text = "move";
            view->m_Type = k_Pointer;
            RecordPartialMove(*e->m_Args[0]);
            if (Aborted())
            {
                return false;
            }
        }
        else
        {
            view->m_Kind = Expr::Kind::Borrow;
            view->m_Text = sig.FnInterfaceMutable() ? "&mut" : "&";
            if (sig.FnInterfaceMutable() && !e->m_Args[0]->m_MutablePlace)
            {
                FailNonthrowing(m_S, "E0104", "an exclusive borrow requires a mutable place", view->m_Span);
                return false;
            }
            view->m_Type = Type::Compose(
                sig.FnInterfaceMutable() ? Type::Form::MutableReference : Type::Form::SharedReference, k_Pointer);
        }
        view->m_Args.push_back(std::move(e->m_Args[0]));
        if (!sig.FnInterfaceOnce())
        {
            auto cast = MakeExpr();
            cast->m_Kind = Expr::Kind::Cast;
            cast->m_Type = Type::Compose(
                sig.FnInterfaceMutable() ? Type::Form::MutableReference : Type::Form::SharedReference, sig);
            cast->m_CastType = cast->m_Type;
            cast->m_Span = view->m_Span;
            cast->m_Args.push_back(std::move(view));
            view = std::move(cast);
        }
        e->m_Args[0] = std::move(view);
        if (!sig.m_Params->empty() && m_Program.IsLangItem(LangItem::Caller, sig.m_Params->back()) &&
            e->m_Args.size() == sig.m_Params->size())
        {
            e->m_Args.push_back(MakeCaller(e->m_Span, sig.m_Params->back()));
        }
        if (e->m_Args.size() - 1 != sig.m_Params->size())
        {
            FailNonthrowing(m_S, "E0102",
                            "wrong argument count for a call through " + Display(k_Pointer) + ": expected " +
                                std::to_string(sig.m_Params->size()) + ", found " +
                                std::to_string(e->m_Args.size() - 1),
                            e->m_Span);
            return false;
        }
        for (size_t i = 0; i < sig.m_Params->size(); ++i)
        {
            Expression(e->m_Args[i + 1], (*sig.m_Params)[i]);
            if (Aborted())
            {
                return false;
            }
        }
        e->m_Type = *sig.m_Element;
        e->m_LinkName.Clear();
        e->m_DynInterface = nullptr;
        e->m_DynSlot = 0;
        return true;
    }
    // R4d d3 slice 3 (D748): `f(a)` on `f: &Fn(A): R` / `&mut FnMut(A): R` calls vtable
    // slot 0 with the env pointer (Backend::dynamic_call, like a d1 `&I` method).
    if (k_Pointer.InterfaceReference() && k_Pointer.m_Element->FnInterface())
    {
        const Type& sig = *k_Pointer.m_Element;
        if ((sig.FnInterfaceMutable() || sig.FnInterfaceOnce()) && k_Pointer.m_Form != Type::Form::MutableReference)
        {
            FailNonthrowing(m_S, "E0423",
                            "a " + Display(sig) +
                                (sig.FnInterfaceOnce() ? " closure can be called only once: call it through `&mut "
                                                       : " closure mutates its captures: call it through `&mut ") +
                                Display(sig) + "`",
                            e->m_Args[0]->m_Span);
            return false;
        }
        if (sig.FnInterfaceOnce() && e->m_Args[0]->m_IsPlace && e->m_Args[0]->m_Kind != Expr::Kind::Move)
        {
            auto view = MakeExpr();
            view->m_Kind = Expr::Kind::Move;
            view->m_Text = "move";
            view->m_Type = k_Pointer;
            view->m_Span = e->m_Args[0]->m_Span;
            RecordPartialMove(*e->m_Args[0]);
            if (Aborted())
            {
                return false;
            }
            view->m_Args.push_back(std::move(e->m_Args[0]));
            e->m_Args[0] = std::move(view);
        }
        if (!sig.m_Params->empty() && m_Program.IsLangItem(LangItem::Caller, sig.m_Params->back()) &&
            e->m_Args.size() == sig.m_Params->size())
        {
            e->m_Args.push_back(MakeCaller(e->m_Span, sig.m_Params->back()));
        }
        if (e->m_Args.size() - 1 != sig.m_Params->size())
        {
            FailNonthrowing(m_S, "E0102",
                            "wrong argument count for a call through " + Display(k_Pointer) + ": expected " +
                                std::to_string(sig.m_Params->size()) + ", found " +
                                std::to_string(e->m_Args.size() - 1),
                            e->m_Span);
            return false;
        }
        for (size_t i = 0; i < sig.m_Params->size(); ++i)
        {
            Expression(e->m_Args[i + 1], (*sig.m_Params)[i]);
            if (Aborted())
            {
                return false;
            }
        }
        e->m_Type = *sig.m_Element;
        e->m_LinkName.Clear();
        e->m_DynInterface = nullptr;
        e->m_DynSlot = 0;
        return true;
    }
    if (!k_Pointer.FnPointer())
    {
        FailNonthrowing(m_S, "E0102",
                        e->m_Args[0]->m_Kind == Expr::Kind::Name
                            ? "binding '" + e->m_Args[0]->m_Text + "' is not callable"
                            : "a value of type " + Display(k_Pointer) + " is not callable (only fn pointers are)",
                        e->m_Args[0]->m_Span);
        return false;
    }
    if (e->m_TypeArgs)
    {
        FailNonthrowing(m_S, "E0102", "a call through a function pointer takes no type arguments", e->m_Span);
        return false;
    }
    if (k_Pointer.CFnPointer() && m_UnsafeDepth == 0)
    {
        RecordStop(m_S, DiagnosticRules::Error(
                            m_S, DiagnosticRules::k_MissingUnsafe, e->m_Span,
                            "a call through C function pointer " + Display(k_Pointer) +
                                " requires an `unsafe { }` block (the caller upholds its contract)",
                            "unsafe-operation",
                            "Verify the operation's safety requirements before introducing an unsafe block."));
        return false;
    }
    const auto& params = *k_Pointer.m_Params;
    const bool k_Variadic = k_Pointer.CVariadic();
    if (!k_Variadic && !params.empty() && m_Program.IsLangItem(LangItem::Caller, params.back()) &&
        e->m_Args.size() == params.size())
    {
        e->m_Args.push_back(MakeCaller(e->m_Span, params.back()));
    }
    if (k_Variadic ? e->m_Args.size() - 1 < params.size() : e->m_Args.size() - 1 != params.size())
    {
        FailNonthrowing(m_S, "E0102",
                        "wrong argument count for a call through " + Display(k_Pointer) + ": expected " +
                            (k_Variadic ? "at least " : "") + std::to_string(params.size()) + ", found " +
                            std::to_string(e->m_Args.size() - 1),
                        e->m_Span);
        return false;
    }
    for (size_t i = 0; i < params.size(); ++i)
    {
        Expression(e->m_Args[i + 1], params[i]);
        if (Aborted())
        {
            return false;
        }
    }
    for (size_t i = params.size() + 1; i < e->m_Args.size(); ++i)
    {
        VariadicArgument(e->m_Args[i]); // H9.1a (D-C78)
        if (Aborted())
        {
            return false;
        }
    }
    e->m_Type = *k_Pointer.m_Element;
    e->m_LinkName.Clear();
    e->m_DynSlot = Expr::k_FnPointerSlot;
    return true;
}
// H9.1a (spec 14 C variadic imports, D-C66): an argument in a `...` slot must already have a
// C default-promoted type; Agni never promotes implicitly (E0870 names the explicit fix).
void Checker::VariadicArgument(E& arg)
{
    if (arg->m_Kind == Expr::Kind::Null)
    {
        FailNonthrowing(m_S, "E0870",
                        "untyped `null` cannot be a C variadic argument (its type is unknown); pass a "
                        "typed null such as `let none: void*? = null;`",
                        arg->m_Span);
        return;
    }
    const bool k_Literal = arg->m_Kind == Expr::Kind::Integer && arg->m_Literal == Expr::Literal::Number;
    if (k_Literal)
    {
        // An integer literal types to `c_int` there; a larger one needs its C type.
        Expression(arg, Type{"u64"});
        if (Aborted())
        {
            return;
        }
        if (arg->m_Constant && *arg->m_Constant > Maximum(Type{"i32"}))
        {
            FailNonthrowing(m_S, "E0870",
                            "integer literal does not fit `c_int` in a C variadic slot; give it a C "
                            "type first: `let v: c_longlong = " +
                                arg->m_Text + ";` (or the C type the format expects)",
                            arg->m_Span);
            return;
        }
        arg->m_Type = Type{"i32"};
        return;
    }
    Expression(arg);
    if (Aborted())
    {
        return;
    }
    const Type& t = arg->m_Type;
    std::string fix;
    if (t.m_Form == Type::Form::Named && t.m_Name == "f32")
    {
        fix = "`as f64` (C promotes float to double)";
    }
    else if (t.m_Form == Type::Form::Named && (t.m_Name == "bool" || t.Character()))
    {
        fix = "`as c_int`";
    }
    else if (t.m_Form == Type::Form::Named && t.Integer() && t.Bits() < 32)
    {
        fix = "`as c_int` (C promotes 8 / 16-bit integers to int)";
    }
    else if ((t.m_Form == Type::Form::Named && ((t.Integer() && t.Bits() <= 64) || t.m_Name == "f64")) || t.Pointer() ||
             t.CFnPointer() || t.NullNiche())
    {
        // c_int / c_uint and every wider C integer, double, raw / nullable pointers,
        // `extern C fn` pointers: these cross `...` as written.
        return;
    }
    else if (const auto* d = DistinctStructure(m_Program, t))
    {
        fix = d->m_CEnum ? "`.repr() as c_int` (a c enum crosses as its representation)"
                         : "`.repr()` (a distinct crosses as its representation)";
    }
    else if (t.StringView() || t.CString() || t.Slice() || t.Reference())
    {
        fix = "a raw pointer (`.c_str()` / `.ptr()` / `&raw x`; no automatic pointer)";
    }
    else
    {
        fix = "a C scalar or raw pointer (aggregates and Agni-only types do not cross `...`)";
    }
    FailNonthrowing(m_S, "E0870", "argument of type '" + Display(t) + "' cannot be passed to a C variadic; use " + fix,
                    arg->m_Span);
}
auto Checker::Lookup(const std::string& name, Span span) -> Binding
{
    RefuseCapture(name, span);
    if (Aborted())
    {
        return {};
    }
    if (name.find('.') != std::string::npos)
    {
        auto dot = name.find('.');
        const auto k_Root = name.substr(0, dot);
        for (auto scope = m_Scopes.ReverseBegin(); scope != m_Scopes.ReverseEnd(); ++scope)
        {
            const auto k_Found = scope->find(k_Root);
            if (k_Found == scope->end())
            {
                continue;
            }
            auto b = k_Found->second;
            while (dot != std::string::npos)
            {
                const auto k_Begin = dot + 1;
                dot = name.find('.', k_Begin);
                while (b.m_Type.Reference() || b.m_Type.m_Form == Type::Form::Owner)
                {
                    b.m_Type = *b.m_Type.m_Element;
                }
                auto f = ResolveField(b.m_Type, name.substr(k_Begin, dot - k_Begin), span).first;
                if (Aborted() || !f)
                {
                    return {};
                }
                if (const auto k_Info = FindDeprecation(f->m_Annotations))
                {
                    std::string label = f->m_Name;
                    if (const auto k_St = m_Program.m_Structures->find(b.m_Type.m_Name);
                        k_St != m_Program.m_Structures->end() && !k_St->second->m_Tuple)
                    {
                        const auto& base = k_St->second->m_InstanceOf ? *k_St->second->m_InstanceOf : *k_St->second;
                        label = base.m_Name + "." + f->m_Name;
                    }
                    EmitDeprecationWarning(m_Program, m_Unit, m_S, span, label, *k_Info, f);
                }
                b.m_Type = f->m_Type;
                b.m_Constant.Reset();
                b.m_FloatingConstant.reset();
            }
            return b;
        }
        auto [target, member] = Qualified(name, span);
        if (Aborted() || !target)
        {
            return {};
        }
        if (const Constant* found = LookupConstantOrAbort(*target, member))
        {
            const Constant& c = *found;
            if (target != &m_Module && !c.m_PublicSymbol)
            {
                RecordStop(m_S, DiagnosticRules::WithSubject(
                                    m_S, "E0111", "constant '" + name + "' is private to module " + target->m_Name,
                                    span, PrivateDeclaration{target->m_Name, c.m_Name, c.m_Span}));
                return {};
            }
            RequireVisibleMember(m_Program, m_Unit, *target, member, name, span);
            if (Aborted())
            {
                return {};
            }
            if (c.m_Poisoned)
            {
                RecordPoisoned();
                return {};
            }
            WarnConstantDeprecated(m_Program, m_Unit, m_S, FindUnitByModule(m_Program, target->m_Name), c, span);
            NoteConstModuleUse(target);
            Binding b{c.m_Type, c.m_Symbol, false, c.m_Expr->m_Constant, c.m_Expr->m_FloatingConstant, c.m_LinkName};
            b.m_View = StaticViewLiteral(c) ? &c : nullptr;
            b.m_Composite = CompositeConstant(c) ? &c : nullptr;
            return b;
        }
        for (const auto& g : target->m_Globals)
        {
            if (!g.m_IsStatic || g.m_Name != member)
            {
                continue;
            }
            // H4.3: another module's static (`m::TICKS`).
            if (target != &m_Module && !g.m_PublicSymbol)
            {
                FailNonthrowing(m_S, "E0111", "static '" + name + "' is private to module " + target->m_Name, span);
                return {};
            }
            RequireVisibleMember(m_Program, m_Unit, *target, member, name, span);
            if (Aborted())
            {
                return {};
            }
            if (g.m_Poisoned)
            {
                RecordPoisoned();
                return {};
            }
            WarnGlobalDeprecated(m_Program, m_Unit, m_S, g, span);
            return {g.m_Type, -1, false, {}, {}, g.m_LinkName};
        }
        ProbeName(m_Program, m_Unit, m_Scopes, m_Symbols, name);
        RecordStop(m_S, MissingName(m_S, DiagnosticRules::k_UnknownConstant, name, span,
                                    "unknown constant '" + name + "'", "resolve-constant"));
        return {};
    }
    for (auto i = m_Scopes.ReverseBegin(); i != m_Scopes.ReverseEnd(); ++i)
    {
        if (i->contains(name))
        {
            const auto& foundBinding = i->at(name);
            if (foundBinding.m_Poisoned)
            {
                RecordPoisoned();
                return {};
            }
            if (const auto* global = m_Symbols.GlobalFor(foundBinding.m_Id))
            {
                WarnGlobalDeprecated(m_Program, m_Unit, m_S, *global, span);
            }
            else if (const auto* constant = m_Symbols.ConstantFor(foundBinding.m_Id))
            {
                WarnConstantDeprecated(m_Program, m_Unit, m_S, &m_Unit, *constant, span);
            }
            return foundBinding;
        }
    }
    if (const auto* symbol = FindImportedSymbol(m_Unit, name);
        symbol && symbol->m_Kind == Unit::ImportedSymbol::Kind::Constant)
    {
        const auto& constants = m_Program.m_Units[symbol->m_Unit]->m_Module.m_Constants;
        for (const auto& constant : constants)
        {
            if (constant.m_Name == symbol->m_Name)
            {
                if (constant.m_Poisoned)
                {
                    RecordPoisoned();
                    return {};
                }
                WarnConstantDeprecated(m_Program, m_Unit, m_S, m_Program.m_Units[symbol->m_Unit].get(), constant, span);
                NoteConstModuleUse(&m_Program.m_Units[symbol->m_Unit]->m_Module);
                Binding b{constant.m_Type,
                          constant.m_Symbol,
                          false,
                          constant.m_Expr->m_Constant,
                          constant.m_Expr->m_FloatingConstant,
                          constant.m_LinkName};
                b.m_View = StaticViewLiteral(constant) ? &constant : nullptr;
                b.m_Composite = CompositeConstant(constant) ? &constant : nullptr;
                return b;
            }
        }
    }
    ProbeName(m_Program, m_Unit, m_Scopes, m_Symbols, name);
    RecordStop(m_S, MissingName(m_S, DiagnosticRules::k_UnknownBinding, name, span, "unknown binding '" + name + "'",
                                "resolve-binding"));
    return {};
}
// R4d d2: a name (or the root of `a.b`) inside a closure literal that names an enclosing
// param / local and is not bound in the closure's own scopes. Checked before any module
// constant / fn / import lookup, so a same-named module item cannot silently stand in for
// the capture.
void Checker::RefuseCapture(const std::string& name, Span span)
{
    if (m_CurrentFunction && m_CurrentFunction->m_Closure)
    {
        const auto k_Root = name.substr(0, name.find('.'));
        if (std::ranges::find(m_CurrentFunction->m_ClosureOuter, k_Root) == m_CurrentFunction->m_ClosureOuter.end())
        {
            return;
        }
        for (size_t i = m_ScopeFloor; i < m_Scopes.Size(); ++i)
        {
            if (m_Scopes[i].contains(k_Root))
            {
                return;
            }
        }
        FailNonthrowing(m_S, "E0901",
                        "closure captures '" + k_Root +
                            "' where captures are not supported yet (a capturing closure inside a "
                            "closure or a generic fn); pass it as a parameter",
                        span);
        return;
    }
}
// RF2.d.7 (Veyl): a non-capturing literal generic over the enclosing fn's parameters (the
// parser gave it them, D755).
auto Checker::ParametricClosure(const Function& f) const -> bool
{
    return f.m_Closure && !f.m_Generics.empty() && m_CurrentFunction && !m_CurrentFunction->m_Generics.empty();
}
// R4d d3: `$closure<N>` when it names a closure literal of this module that captures.
auto Checker::CapturingClosure(const std::string& name, Span span) -> Function*
{
    if (!name.starts_with("$closure") || !m_Functions.contains(name))
    {
        return nullptr;
    }
    if (g_ActiveBodyCtx && g_ActiveBodyCtx->m_Speculative)
    {
        DeferNonInstanceTask();
        return nullptr;
    }
    auto* f = FindFunction(name, span);
    if (Aborted() || !f || !f->m_Closure)
    {
        return nullptr;
    }
    if (!f->m_ClosureScanned)
    {
        std::vector<std::string> rebound;
        f->m_ClosureScanned = true; // before the scan: a nested literal never loops back
        ScanClosure(*f, rebound,
                    [&](const std::string& inner)
                    {
                        return CapturingClosure(inner, span);
                    });
        if (Aborted())
        {
            return nullptr;
        }
        for (const auto& c : f->m_ClosureCaptures)
        {
            const std::string k_Root(c.RootName());
            if (std::ranges::find(rebound, k_Root) != rebound.end())
            {
                FailNonthrowing(m_S, "E0901",
                                "closure rebinds captured name '" + k_Root + "' in its body; rename the inner binding",
                                f->m_Span);
                return nullptr;
            }
        }
    }
    return f->m_ClosureCaptures.empty() ? nullptr : f;
}
void Checker::InferClosure(Function& f, ExpectedType output, bool forceBody)
{
    if (f.m_Closure && g_ActiveBodyCtx && g_ActiveBodyCtx->m_Speculative)
    {
        DeferNonInstanceTask();
        return;
    }
    if ((!ClosureNeedsInference(f) && !forceBody) || !m_CheckedClosures.insert(f.m_Name).second)
    {
        return;
    }
    // An outer T can occur solely in the expected result, as in
    // `let f: fn(): T? = fn() => null;`. Its pointer still needs substitution.
    if (output && m_CurrentFunction && f.m_Generics.empty() && NeedsSubstitution(*output))
    {
        f.m_Generics = m_CurrentFunction->m_Generics;
    }
    const ClosureScope k_Scope(*this);
    if (!f.m_InferClosureResult)
    {
        // `{ ... }` block closure with omitted `: R` or omitted parameter types:
        // fill omitted result from immediate context if concrete, else default to void.
        if (f.m_Result.m_Form == Type::Form::Named && f.m_Result.m_Name.Empty())
        {
            f.m_Result = (output && (output->m_Form != Type::Form::Named || !output->m_Name.Empty()))
                             ? *output
                             : CanonicalType("void");
        }
        if (f.m_Result.ContainsBorrow())
        {
            ValidateClosureBorrowResult(m_S, f, f.m_Result);
            if (Aborted())
            {
                return;
            }
        }
        Body(f);
        return;
    }
    // Only an explicit : void permits a value to be ignored. A void target
    // must still check the actual expression type before matching the target.
    if (output && output->m_Name != "void")
    {
        if (output->ContainsBorrow())
        {
            ValidateClosureBorrowResult(m_S, f, *output);
            if (Aborted())
            {
                return;
            }
        }
        f.m_Result = *output;
        f.m_Body->m_Statements.front()->m_Kind = Stmt::Kind::Return;
    }
    else
    {
        m_InferredReturn.m_Site = f.m_Body->m_Statements.front().Get();
    }
    Body(f);
}
// R4d d3 (D746): a capturing closure literal = an initializer of its anonymous ref struct
// `mod.$closure<N>$env` whose fields borrow the captures (`&x`, or `&mut x` when the body
// mutates x), so the b6 / b7 engine holds the loans to the value's last use. The closure fn
// gets the hidden first param `$env: &Env` (Fn) / `&mut Env` (FnMut).
void Checker::ClosureValue(E& e, Function& closure, const std::optional<Type>& expected, ExpectedType output)
{
    if (closure.m_InlineHint.empty() && m_CurrentFunction &&
        (m_CurrentFunction->m_InlineHint == "inline" || m_CurrentFunction->m_InlineHint == "always"))
    {
        closure.m_InlineHint = "always";
    }
    const ClosureContext k_Ctx = ClosureContextOf(expected ? &*expected : nullptr, output.m_Ptr);
    const bool k_FilledParams = FillClosureContext(m_S, m_CurrentFunction, closure, k_Ctx, e->m_Span);
    if (Aborted())
    {
        return;
    }
    const ExpectedType k_InferredOut = k_Ctx.m_Result ? ExpectedType(&*k_Ctx.m_Result)
                                                      : (output && !output->SignatureLeaf() ? output : ExpectedType{});
    RecordBodyEffect(m_Program, SummaryEffect::Closure);
    // d3 slice 4 (D749): a closure nested in a closure captures the enclosing closure's own
    // params / locals like any local. d3 slice 5 (D750): a name from beyond it is the
    // enclosing closure's own capture (its scan took the inner captures), so the inner env
    // chains through `$env`: the source place is `$env.x` (a by-copy field) or `*$env.x`.
    // FR-46: captures may carry a dotted field projection path (e.g. `pair.b`); each
    // surviving projection gets a unique sanitized `$env` field name (e.g. `pair$b`) and
    // initializes from that field place so the borrow checker tracks disjoint loans.
    struct Source
    {
        Type m_Type;
        bool m_Mut = false;
        bool m_Chained = false, m_OuterCopy = false;
        std::string m_FieldName;
        std::string m_Suffix;
    };
    const auto k_IsPathPrefix = [](std::string_view path, std::string_view prefix) -> bool
    {
        if (path.size() < prefix.size() || !path.starts_with(prefix))
        {
            return false;
        }
        return path.size() == prefix.size() || path[prefix.size()] == '.';
    };
    const auto k_HasLayoutAttr = [](const std::vector<BuiltinAnnotation>& attrs, std::string_view attrName) -> bool
    {
        return std::ranges::any_of(attrs,
                                   [&](const BuiltinAnnotation& attr)
                                   {
                                       return attr.m_Space == "layout" && attr.m_Name == attrName;
                                   });
    };
    const auto k_IsPacked = [&](const Structure& st) -> bool
    {
        return k_HasLayoutAttr(st.m_Annotations, "packed") ||
               (st.m_InstanceOf && k_HasLayoutAttr(st.m_InstanceOf->m_Annotations, "packed"));
    };
    const auto k_HasTaskAttr = [](const std::vector<BuiltinAnnotation>& anns, std::string_view name) -> bool
    {
        return std::ranges::any_of(anns,
                                   [&](const BuiltinAnnotation& a)
                                   {
                                       return a.m_Space == "task" && a.m_Name == name;
                                   });
    };
    const auto k_IsFixed = [&](const Structure& st) -> bool
    {
        return k_HasTaskAttr(st.m_Annotations, "fixed") ||
               (st.m_InstanceOf && k_HasTaskAttr(st.m_InstanceOf->m_Annotations, "fixed"));
    };
    // d4 slice 4 (D756): `x(..)` on a captured FnMut value (`own FnMut`, an FnMut closure,
    // an FnMut-bounded F) needs `&mut x`: the env holds it exclusively (FnMut env).
    const auto k_CallsMutably = [&](const Type& held)
    {
        const Type& t = held.m_Form == Type::Form::MutableReference && held.m_Element && !held.InterfaceReference()
                            ? *held.m_Element
                            : held;
        if (t.OwnedClosure())
        {
            return t.m_Element->FnInterfaceMutable();
        }
        if (const auto* bound = FnBounded(t))
        {
            return bound->m_FnBoundMutable;
        }
        const auto k_Found = m_Program.m_Structures->find(t.m_Name.Str());
        return t.m_Form == Type::Form::Named && k_Found != m_Program.m_Structures->end() &&
               k_Found->second->m_Closure && k_Found->second->m_ClosureMutable;
    };
    struct RootLookup
    {
        Source m_Source;
        std::string m_MatchedPath;
        bool m_ThroughShared = false;
    };
    const auto k_SourceOf = [&](const std::string& rawPath) -> RootLookup
    {
        const auto k_Root = rawPath.substr(0, rawPath.find('.'));
        if (m_CurrentFunction && m_CurrentFunction->m_Closure)
        {
            bool local = false;
            for (size_t i = m_ScopeFloor; i < m_Scopes.Size() && !local; ++i)
            {
                local = m_Scopes[i].contains(k_Root);
            }
            const auto& outer = *m_CurrentFunction;
            const Function::Capture* bestOuter = nullptr;
            size_t bestLen = 0;
            if (!local)
            {
                for (const auto& oc : outer.m_ClosureCaptures)
                {
                    const auto k_OcPath = oc.CapturePath();
                    if (k_IsPathPrefix(rawPath, k_OcPath) && k_OcPath.size() > bestLen)
                    {
                        bestLen = k_OcPath.size();
                        bestOuter = &oc;
                    }
                }
            }
            if (bestOuter && !outer.m_Parameters.empty() && outer.m_Parameters[0].m_Name == "$env")
            {
                // An FnOnce closure takes `$env` by value (no element); Fn / FnMut by
                // reference.
                const auto& envType = outer.m_Parameters[0].m_Type;
                const auto& env =
                    *m_Program.m_Structures->at((envType.m_Element ? envType.m_Element->m_Name : envType.m_Name).Str());
                const auto k_Field = std::ranges::find_if(env.m_Fields,
                                                          [&](const auto& f)
                                                          {
                                                              return f.m_Name == bestOuter->m_Name;
                                                          });
                if (k_Field != env.m_Fields.end())
                {
                    const std::string k_Matched(bestOuter->CapturePath());
                    if (bestOuter->m_ByCopy)
                    {
                        const bool k_EnvMut = envType.m_Form != Type::Form::SharedReference;
                        return {{k_Field->m_Type, k_EnvMut, true, true, bestOuter->m_Name, {}}, k_Matched, !k_EnvMut};
                    }
                    const bool k_RefMut = k_Field->m_Type.m_Form == Type::Form::MutableReference;
                    return {{*k_Field->m_Type.m_Element, k_RefMut, true, false, bestOuter->m_Name, {}},
                            k_Matched,
                            !k_RefMut};
                }
            }
            if (!local)
            {
                FailNonthrowing(m_S, "E0901",
                                "closure nested in a closure captures '" + rawPath +
                                    "' that the enclosing closure does not capture; copy or borrow "
                                    "it into a local of the enclosing closure first",
                                e->m_Span);
                return {};
            }
        }
        const auto k_B = Lookup(k_Root, e->m_Span);
        if (Aborted())
        {
            return {};
        }
        return {{k_B.m_Type, k_B.m_Mut, false, false, k_Root, {}}, k_Root, false};
    };
    const auto k_ProjectPath = [&](const RootLookup& root, std::string_view fullPath, bool allowPartialMove,
                                   std::string& outPath, Type& outType, bool& outMut) -> bool
    {
        outPath = root.m_MatchedPath;
        Type curType = root.m_Source.m_Type;
        bool curMut = root.m_Source.m_Mut;
        bool sawSharedRef = root.m_ThroughShared;
        if (fullPath.size() <= root.m_MatchedPath.size())
        {
            outType = curType;
            outMut = curMut;
            return true;
        }
        std::string_view rest = fullPath.substr(root.m_MatchedPath.size() + 1);
        while (!rest.empty())
        {
            const auto k_Dot = rest.find('.');
            const auto k_Seg = k_Dot == std::string_view::npos ? rest : rest.substr(0, k_Dot);
            Type stepType = curType;
            bool stepMut = curMut;
            bool stepSawShared = sawSharedRef;
            while (stepType.Reference() && !stepType.InterfaceReference() && stepType.m_Element)
            {
                if (stepType.m_Form == Type::Form::SharedReference)
                {
                    stepSawShared = true;
                    stepMut = false;
                }
                else
                {
                    stepMut = !stepSawShared;
                }
                stepType = *stepType.m_Element;
            }
            if (stepType.m_Form != Type::Form::Named || stepType.FnPointer())
            {
                break;
            }
            const auto k_StructIt = m_Program.m_Structures->find(stepType.m_Name.Str());
            if (k_StructIt == m_Program.m_Structures->end() || !k_StructIt->second)
            {
                break;
            }
            const Structure& st = *k_StructIt->second;
            if (st.m_Poisoned || st.m_CUnion || st.m_COpaque || st.m_CEnum || st.m_Distinct)
            {
                break;
            }
            if (st.m_ModuleName != m_Module.m_Name && !st.m_PublicSymbol)
            {
                break;
            }
            if (k_IsPacked(st) || k_IsFixed(st))
            {
                break;
            }
            if (!allowPartialMove && (st.HasDestructor() || st.m_Linear))
            {
                break;
            }
            const auto k_FieldIt = std::ranges::find(st.m_Fields, k_Seg, &Field::m_Name);
            if (k_FieldIt == st.m_Fields.end())
            {
                break;
            }
            if (st.m_ModuleName != m_Module.m_Name &&
                (!k_FieldIt->m_PublicSymbol || PackageHidden(m_Program, m_Unit, *k_FieldIt, st.m_ModuleName)))
            {
                break;
            }
            if (k_HasLayoutAttr(k_FieldIt->m_Annotations, "bits"))
            {
                break;
            }
            // FR-372: stop before projecting a reborrowable `&mut` root into a noncopyable
            // borrow-holding field (e.g. a `DerefMut` guard), keeping the outer `&mut` capture
            // instead of failing E0901 on the field type.
            if (allowPartialMove && k_FieldIt->m_Type.ContainsBorrow() && !k_FieldIt->m_Type.Copyable() &&
                !(k_FieldIt->m_Type.m_Form == Type::Form::MutableReference &&
                  !k_FieldIt->m_Type.InterfaceReference()) &&
                !(k_FieldIt->m_Type.BorrowParameter() && !k_FieldIt->m_Type.Copyable()))
            {
                break;
            }
            outPath.push_back('.');
            outPath.append(k_Seg);
            curType = k_FieldIt->m_Type;
            curMut = stepMut;
            sawSharedRef = stepSawShared;
            rest = k_Dot == std::string_view::npos ? std::string_view{} : rest.substr(k_Dot + 1);
        }
        outType = curType;
        outMut = curMut;
        return rest.empty();
    };
    const auto k_SourcePlace = [&](const Source& src) -> E
    {
        auto base = MakeExpr();
        base->m_Kind = Expr::Kind::Name;
        base->m_Text = src.m_Chained ? "$env." + src.m_FieldName : src.m_FieldName;
        base->m_Span = e->m_Span;
        if (!src.m_Chained)
        {
            if (!src.m_Suffix.empty())
            {
                base->m_Text.push_back('.');
                base->m_Text.append(src.m_Suffix);
            }
            return base;
        }
        if (!src.m_OuterCopy)
        {
            auto deref = MakeExpr();
            deref->m_Kind = Expr::Kind::Dereference;
            deref->m_Text = "*";
            deref->m_Span = e->m_Span;
            deref->m_Args.push_back(std::move(base));
            base = std::move(deref);
        }
        std::string_view rest = src.m_Suffix;
        while (!rest.empty())
        {
            const auto k_Dot = rest.find('.');
            const auto k_Seg = k_Dot == std::string_view::npos ? rest : rest.substr(0, k_Dot);
            auto member = MakeExpr();
            member->m_Kind = Expr::Kind::Member;
            member->m_Text = std::string(k_Seg);
            member->m_Span = e->m_Span;
            member->m_Args.push_back(std::move(base));
            base = std::move(member);
            rest = k_Dot == std::string_view::npos ? std::string_view{} : rest.substr(k_Dot + 1);
        }
        return base;
    };
    struct ResolvedCapture
    {
        Function::Capture m_Capture;
        Source m_Source;
        std::string m_Path;
        bool m_FullyResolved = false;
    };
    std::vector<ResolvedCapture> resolved;
    resolved.reserve(closure.m_ClosureCaptures.size());
    for (const auto& c : closure.m_ClosureCaptures)
    {
        const std::string k_RawPath(c.CapturePath());
        auto root = k_SourceOf(k_RawPath);
        if (Aborted())
        {
            return;
        }
        std::string acceptedPath;
        Type resolvedType;
        bool resolvedMut = false;
        const bool k_FullyResolved =
            k_ProjectPath(root, k_RawPath, !c.m_Consumed, acceptedPath, resolvedType, resolvedMut);
        Source src = std::move(root.m_Source);
        src.m_Type = std::move(resolvedType);
        src.m_Mut = resolvedMut;
        if (acceptedPath.size() > root.m_MatchedPath.size())
        {
            src.m_Suffix = acceptedPath.substr(root.m_MatchedPath.size() + 1);
        }
        resolved.push_back({c, std::move(src), std::move(acceptedPath), k_FullyResolved});
    }
    const auto k_MergeInto = [&](ResolvedCapture& dst, const ResolvedCapture& src, bool strictlyDeeper)
    {
        dst.m_Capture.m_Receiver = dst.m_Capture.m_Receiver || src.m_Capture.m_Receiver;
        dst.m_Capture.m_Consumed = dst.m_Capture.m_Consumed || src.m_Capture.m_Consumed;
        dst.m_Capture.m_Moved = dst.m_Capture.m_Moved || src.m_Capture.m_Moved;
        if (!strictlyDeeper && src.m_FullyResolved)
        {
            dst.m_Capture.m_Assigned = dst.m_Capture.m_Assigned || src.m_Capture.m_Assigned;
            dst.m_Capture.m_WrittenThrough = dst.m_Capture.m_WrittenThrough || src.m_Capture.m_WrittenThrough;
            dst.m_Capture.m_Called = dst.m_Capture.m_Called || src.m_Capture.m_Called;
            dst.m_Capture.m_Methods.insert(dst.m_Capture.m_Methods.end(), src.m_Capture.m_Methods.begin(),
                                           src.m_Capture.m_Methods.end());
            dst.m_Capture.m_Passed.insert(dst.m_Capture.m_Passed.end(), src.m_Capture.m_Passed.begin(),
                                          src.m_Capture.m_Passed.end());
            return;
        }
        // A deeper path collapsed into an ancestor prefix writes through the ancestor
        // rather than rebinding it.
        dst.m_Capture.m_WrittenThrough =
            dst.m_Capture.m_WrittenThrough || src.m_Capture.m_WrittenThrough || src.m_Capture.m_Assigned;
        if (src.m_Capture.m_Called)
        {
            if (!src.m_FullyResolved || k_CallsMutably(src.m_Source.m_Type))
            {
                dst.m_Capture.m_Receiver = true;
            }
        }
        for (const auto& method : src.m_Capture.m_Methods)
        {
            if (!src.m_FullyResolved || MutatingMethod(src.m_Source.m_Type, method))
            {
                dst.m_Capture.m_Receiver = true;
            }
        }
        if (!src.m_Capture.m_Passed.empty() &&
            (!src.m_FullyResolved || src.m_Source.m_Type.m_Form == Type::Form::MutableReference))
        {
            dst.m_Capture.m_WrittenThrough = true;
        }
    };
    // Normalize every truncated path onto its prefix before duplicate/prefix merging
    // so whole-place flags from other captures merged into the survivor are preserved.
    for (auto& item : resolved)
    {
        if (!item.m_FullyResolved)
        {
            Function::Capture normalized;
            normalized.m_Name = item.m_Path;
            ResolvedCapture normItem{std::move(normalized), item.m_Source, item.m_Path, true};
            k_MergeInto(normItem, item, true);
            item.m_Capture = std::move(normItem.m_Capture);
            item.m_FullyResolved = true;
        }
    }
    // Keep only prefix-minimal paths, preserving first-seen deterministic order.
    std::vector<size_t> survivors;
    survivors.reserve(resolved.size());
    for (size_t i = 0; i < resolved.size(); ++i)
    {
        bool subsumed = false;
        for (size_t j = 0; j < resolved.size(); ++j)
        {
            if (i == j)
            {
                continue;
            }
            if (resolved[j].m_Path.size() < resolved[i].m_Path.size() &&
                k_IsPathPrefix(resolved[i].m_Path, resolved[j].m_Path))
            {
                subsumed = true;
                break;
            }
        }
        if (subsumed)
        {
            continue;
        }
        const auto k_Existing = std::ranges::find_if(survivors,
                                                     [&](size_t idx)
                                                     {
                                                         return resolved[idx].m_Path == resolved[i].m_Path;
                                                     });
        if (k_Existing != survivors.end())
        {
            k_MergeInto(resolved[*k_Existing], resolved[i], false);
        }
        else
        {
            survivors.push_back(i);
        }
    }
    for (size_t i = 0; i < resolved.size(); ++i)
    {
        if (std::ranges::find(survivors, i) != survivors.end())
        {
            continue;
        }
        size_t bestIdx = SIZE_MAX;
        size_t bestLen = 0;
        for (const size_t k_Cand : survivors)
        {
            if (resolved[k_Cand].m_Path.size() < resolved[i].m_Path.size() &&
                k_IsPathPrefix(resolved[i].m_Path, resolved[k_Cand].m_Path) && resolved[k_Cand].m_Path.size() > bestLen)
            {
                bestLen = resolved[k_Cand].m_Path.size();
                bestIdx = k_Cand;
            }
        }
        if (bestIdx != SIZE_MAX)
        {
            k_MergeInto(resolved[bestIdx], resolved[i], true);
        }
    }
    std::set<std::string> usedFieldNames;
    for (const size_t k_Idx : survivors)
    {
        if (resolved[k_Idx].m_Path.find('.') == std::string::npos)
        {
            usedFieldNames.insert(resolved[k_Idx].m_Path);
        }
    }
    const auto k_UniqueFieldName = [&](std::string_view path) -> std::string
    {
        std::string base(path);
        std::ranges::replace(base, '.', '$');
        std::string candidate = base;
        size_t suffix = 1;
        while (!usedFieldNames.insert(candidate).second)
        {
            candidate = base + "$" + std::to_string(suffix++);
        }
        return candidate;
    };
    closure.m_ClosureCaptures.clear();
    closure.m_ClosureCaptures.reserve(survivors.size());
    std::vector<Source> sources;
    sources.reserve(survivors.size());
    for (const size_t k_Idx : survivors)
    {
        auto& item = resolved[k_Idx];
        if (item.m_Path.find('.') == std::string::npos)
        {
            item.m_Capture.m_Name = item.m_Path;
            item.m_Capture.m_Path.clear();
        }
        else
        {
            item.m_Capture.m_Name = k_UniqueFieldName(item.m_Path);
            item.m_Capture.m_Path = item.m_Path;
        }
        closure.m_ClosureCaptures.push_back(std::move(item.m_Capture));
        sources.push_back(std::move(item.m_Source));
    }
    // d3 slice 7 (D755): in a generic fn the closure fn and its env are generic over the
    // enclosing fn's parameters: the env is a template whose parametric instance (`Env<T>`)
    // types the literal, and each generic instance substitutes both (Instantiator).
    const bool k_GenericEnv = m_CurrentFunction && !m_CurrentFunction->m_Generics.empty();
    if (k_GenericEnv && closure.m_Generics.empty())
    {
        closure.m_Generics = m_CurrentFunction->m_Generics;
    }
    if (expected && expected->FnPointer())
    {
        FailNonthrowing(m_S, "E0423",
                        "a capturing closure cannot become a function pointer " + Display(*expected) +
                            " (it borrows '" + std::string(closure.m_ClosureCaptures.front().CapturePath()) +
                            "'); call it directly, or capture nothing",
                        e->m_Span);
        return;
    }
    auto made = std::make_unique<Structure>();
    auto& env = *made;
    env.m_Name = closure.m_Name + "$env";
    env.m_ModuleName = m_Module.m_Name;
    env.m_Span = closure.m_Span;
    env.m_RefStruct = true;
    env.m_Closure = &closure;
    env.m_Type = Type{m_Module.m_Name + "." + env.m_Name};
    env.m_Type.m_Traits = std::make_shared<TypeTraits>();
    env.m_Type.m_Traits->m_Borrows = true;
    bool anyBorrow = false;
    std::vector<bool> inferredMoves(closure.m_ClosureCaptures.size(), false);
    for (size_t ci = 0; ci < closure.m_ClosureCaptures.size(); ++ci)
    {
        auto& c = closure.m_ClosureCaptures[ci];
        const std::string k_CapLabel(c.CapturePath());
        const auto& b = sources[ci];
        const bool k_MutatingCall = c.m_Called && k_CallsMutably(b.m_Type);
        // An `own FnOnce` capture called in the body is moved out: an owned one makes the
        // closure FnOnce, a borrowed one is inferred moved by L7.8 M1 below.
        const auto* onceBound = FnBounded(b.m_Type);
        const bool k_RefOnceCapture = b.m_Type.InterfaceReference() && b.m_Type.m_Element->FnInterfaceOnce();
        if (c.m_Called && ((b.m_Type.OwnedClosure() && b.m_Type.m_Element->FnInterfaceOnce()) || k_RefOnceCapture ||
                           (onceBound && onceBound->m_FnBoundOnce)))
        {
            c.m_Consumed = true;
        }
        const bool k_Opaque = b.m_Type.BorrowParameter() && !b.m_Type.Copyable();
        bool mutBody = c.m_Assigned || c.m_WrittenThrough || k_MutatingCall || (c.m_Receiver && b.m_Mut);
        for (const auto& m : c.m_Methods)
        {
            mutBody = mutBody || (b.m_Mut && MutatingMethod(b.m_Type, m));
        }
        // L7.8 (M1): a capture moved/consumed in the body is inferred moved; M2: a copyable
        // unmutated capture in an owning closure context (`new fn`) is inferred copied.
        if (!c.m_Moved && c.m_Consumed && (!b.m_Type.Reference() || k_RefOnceCapture) &&
            (!b.m_Type.ContainsBorrow() || k_Opaque || k_RefOnceCapture))
        {
            c.m_Moved = true;
            inferredMoves[ci] = true;
        }
        else if (!c.m_Moved && m_OwningClosureContext && b.m_Type.Copyable() && !b.m_Type.ContainsBorrow())
        {
            if (mutBody)
            {
                std::string msg = "closure mutates '";
                msg += k_CapLabel;
                msg += "' in an owning closure, which would only mutate an inferred copy; "
                       "write `new fn [move ";
                msg += k_CapLabel;
                msg += "](..)` to mutate an explicit copy";
                auto diagnostic = DiagnosticRules::Error(
                    m_S, DiagnosticRules::k_StorageBoxedCapture, e->m_Span, std::move(msg), "box-closure",
                    "Write `[move " + k_CapLabel + "]` if an independent copy should mutate.");
                diagnostic.m_Facts->m_Place = k_CapLabel;
                if (e->m_Span.m_Start < e->m_Span.m_End && e->m_Span.m_End <= m_S.m_Text.size())
                {
                    diagnostic.m_Facts->m_Origin.push_back(
                        {"capture", m_S.Locate(e->m_Span), "mutated copyable capture without `[move]`"});
                }
                RecordStop(m_S, std::move(diagnostic));
                return;
            }
            c.m_Moved = true;
            inferredMoves[ci] = true;
        }
        if (c.m_Moved)
        {
            // d4 (D751): `[move x]`: the env owns x (field type = x's type, initializer
            // `move x`), the body reads / writes `$env.x`; moving it out makes FnOnce.
            // d4 slice 3 (D753): moving an enclosing closure's owned capture made that
            // closure FnOnce (its scan saw this list), so its `$env` is by value and the
            // initializer `move $env.x` is a partial move of it.
            if (b.m_Chained && !b.m_Type.Copyable() && m_CurrentFunction->m_Parameters[0].m_Type.m_Element)
            {
                std::string msg = "closure nested in a closure moves '";
                msg += k_CapLabel;
                msg += "', which the enclosing closure captures by reference; move it "
                       "into the enclosing closure first with `fn [move ";
                msg += k_CapLabel;
                msg += "](..)`";
                FailNonthrowing(m_S, "E0901", std::move(msg), e->m_Span);
                return;
            }
            bool mut = c.m_Assigned || c.m_WrittenThrough || k_MutatingCall ||
                       (inferredMoves[ci] ? (c.m_Receiver && b.m_Mut) : c.m_Receiver);
            for (const auto& m : c.m_Methods)
            {
                mut = mut || ((!inferredMoves[ci] || b.m_Mut) && MutatingMethod(b.m_Type, m));
            }
            c.m_ByCopy = true;
            if (c.m_Consumed && !b.m_Type.Copyable())
            {
                env.m_ClosureOnce = true;
            }
            env.m_ClosureMutable = env.m_ClosureMutable || mut;
            anyBorrow = anyBorrow || b.m_Type.ContainsBorrow();
            Field field;
            field.m_Name = c.m_Name;
            field.m_Type = b.m_Type;
            field.m_Span = e->m_Span;
            env.m_Fields.push_back(std::move(field));
            continue;
        }
        // DF.3b slice 5 (D766): a noncopyable `ref F` value (an `Fn..`-bounded parameter)
        // is captured by reference like an owned value (`&f` / `&mut f` env field); its
        // opaque loans sit one carried level below the env's (src/borrow/engine.h, D767).
        if (c.m_Consumed && !b.m_Type.Copyable() && (!b.m_Type.ContainsBorrow() || k_Opaque))
        {
            std::string msg = "closure moves captured '";
            msg += k_CapLabel;
            msg += "' out of its borrow; capture it by value with `fn [move ";
            msg += k_CapLabel;
            msg += "](..)`";
            FailNonthrowing(m_S, "E0205", std::move(msg), e->m_Span);
            return;
        }
        anyBorrow = true;
        if (b.m_Type.m_Form == Type::Form::MutableReference && !b.m_Type.InterfaceReference())
        {
            // d3 slice 4 (D749): a `&mut T` capture (`self: &mut S`) reborrows into the env:
            // `&*x` when the body only reads through it, `&mut *x` (an FnMut env holding the
            // exclusive loan) when it assigns / takes `&mut` / calls a mutating method.
            const auto& pointee = *b.m_Type.m_Element;
            if (c.m_Assigned && !c.m_WrittenThrough)
            {
                std::string msg = "closure assigns captured reference '";
                msg += k_CapLabel;
                msg += "' itself; rebinding a captured borrow is not supported, "
                       "assign through it ('*";
                msg += k_CapLabel;
                msg += " = ..') or pass it as a parameter";
                FailNonthrowing(m_S, "E0901", std::move(msg), e->m_Span);
                return;
            }
            bool mut = c.m_Assigned || c.m_WrittenThrough || c.m_Receiver || k_MutatingCall;
            for (const auto& m : c.m_Methods)
            {
                mut = mut || MutatingMethod(pointee, m);
            }
            for (const auto& [k_Callee, k_Index] : c.m_Passed)
            {
                mut = mut || PassesMutably(closure, sources, k_Callee, k_Index);
            }
            c.m_ByCopy = true;
            c.m_Reborrow = mut ? 2 : 1;
            env.m_ClosureMutable = env.m_ClosureMutable || mut;
            Field field;
            field.m_Name = c.m_Name;
            field.m_Type = mut ? b.m_Type : Type::Compose(Type::Form::SharedReference, pointee);
            field.m_Span = e->m_Span;
            env.m_Fields.push_back(std::move(field));
            continue;
        }
        if (b.m_Type.ContainsBorrow() && !k_Opaque)
        {
            // d3 slice 3 (D748): a shared borrow (`&T`, `self: &S`, `Slice<T>`,
            // StringView) is copied into the env as-is; its loans become the env's.
            // d3 slice 4 (D749): any copyable borrow-holding value (a shared-only ref
            // struct too) copies the same way.
            if (!b.m_Type.Copyable())
            {
                std::string msg = "closure captures '";
                msg += k_CapLabel;
                msg += "' of borrowed type ";
                msg += Display(b.m_Type);
                msg += ": borrowing a noncopyable ref struct or `&mut` interface "
                       "reference into a closure is not supported; move it in with "
                       "`fn [move ";
                msg += k_CapLabel;
                msg += "](..)` or pass it as a parameter";
                FailNonthrowing(m_S, "E0901", std::move(msg), e->m_Span);
                return;
            }
            if (c.m_Assigned)
            {
                FailNonthrowing(m_S, "E0901",
                                "closure assigns captured borrow '" + k_CapLabel +
                                    "'; rebinding a captured borrow is not supported, pass it as a "
                                    "parameter",
                                e->m_Span);
                return;
            }
            c.m_ByCopy = true;
            Field field;
            field.m_Name = c.m_Name;
            field.m_Type = b.m_Type;
            field.m_Span = e->m_Span;
            env.m_Fields.push_back(std::move(field));
            continue;
        }
        // `(*o).n = v` / `*o = v` on an `own T` write through the binding (the place walk
        // clears `assigned` at a Dereference), so they need the same `&mut` env slot.
        bool mut = c.m_Assigned || c.m_WrittenThrough || (c.m_Receiver && b.m_Mut) || (k_MutatingCall && b.m_Mut);
        for (const auto& m : c.m_Methods)
        {
            mut = mut || (b.m_Mut && MutatingMethod(b.m_Type, m));
        }
        env.m_ClosureMutable = env.m_ClosureMutable || mut;
        Field field;
        field.m_Name = c.m_Name;
        field.m_Type = Type::Compose(mut ? Type::Form::MutableReference : Type::Form::SharedReference, b.m_Type);
        field.m_Span = e->m_Span;
        env.m_Fields.push_back(std::move(field));
    }
    if (!closure.m_ClosureRewritten)
    {
        closure.m_ClosureRewritten = true;
        RewriteClosure(closure, env, k_InferredOut.m_Ptr,
                       [this](const Type& type, const std::string& memberName, Span span) -> const Type*
                       {
                           const auto* member = ResolveField(type, memberName, span, false).first;
                           return !Aborted() && member ? &member->m_Type : nullptr;
                       });
        if (Aborted())
        {
            return;
        }
    }
    // d4 (D751): an env of only owned (moved) captures borrows nothing: an ordinary struct
    // (may outlive the frame, drops its captures once).
    env.m_RefStruct = anyBorrow;
    env.m_Type.m_Traits->m_Borrows = anyBorrow;
    SettleFields(env);
    if (Aborted())
    {
        return;
    }
    if (env.m_ClosureOnce)
    {
        env.m_Type.m_Traits->m_Copyable = false;
    }
    const bool k_MutableEnv = env.m_ClosureMutable;
    const bool k_OnceEnv = env.m_ClosureOnce;
    (*m_Program.m_Structures)[env.m_Type.m_Name.Str()] = &env;
    m_Program.m_ClosureEnvironments.push_back(std::move(made));
    Type envType = env.m_Type;
    if (k_GenericEnv)
    {
        env.m_Generics = closure.m_Generics;
        env.m_GenericUnit = &m_Unit;
        std::vector<Type> identity;
        identity.reserve(closure.m_Generics.size());
        for (const auto& g : closure.m_Generics)
        {
            identity.push_back(g.m_Type);
        }
        envType = InstantiateType(m_Program, &env, nullptr, std::move(identity), &m_Unit, e->m_Span);
        if (Aborted())
        {
            return;
        }
    }
    else
    {
        std::set<std::string> active;
        MeasureLayout(m_Program, ActiveWorkerLayouts(), active, envType, m_S, e->m_Span);
        if (Aborted())
        {
            return;
        }
    }
    const Type k_ParamType =
        k_OnceEnv ? envType
                  : Type::Compose(k_MutableEnv ? Type::Form::MutableReference : Type::Form::SharedReference, envType);
    if (closure.m_Parameters.empty() || closure.m_Parameters[0].m_Name != "$env")
    {
        Parameter p;
        p.m_Name = "$env";
        p.m_Type = k_ParamType;
        p.m_Span = closure.m_Span;
        p.m_MutableBinding = false;
        closure.m_Parameters.insert(closure.m_Parameters.begin(), std::move(p));
        // The signature pass resolved the written result against user parameters.
        // Both the body and each direct call now have the environment at slot zero.
        // A contextual result is resolved later by infer_closure, after insertion.
        if (closure.m_BorrowSource)
        {
            ++*closure.m_BorrowSource;
        }
        if (closure.m_BorrowSourcesMore)
        {
            auto more = std::make_shared<std::vector<size_t>>(*closure.m_BorrowSourcesMore);
            for (size_t& index : *more)
            {
                ++index;
            }
            closure.m_BorrowSourcesMore = std::move(more);
        }
        // A result from an exclusive input also carries any loans stored there.
        // Translate the existing user signature without making the environment
        // a store candidate or changing the plan shared by other instances.
        if (closure.m_StoreInto)
        {
            auto plan = std::make_shared<std::vector<StoreInto>>(*closure.m_StoreInto);
            for (auto& entry : *plan)
            {
                ++entry.m_Dest;
                for (auto& from : entry.m_Sources)
                {
                    ++from.m_Index;
                }
            }
            closure.m_StoreInto = std::move(plan);
        }
    }
    else
    {
        closure.m_Parameters[0].m_Type = k_ParamType;
    }
    if (closure.m_AsyncFunction && !closure.m_Result.ContainsBorrow() && closure.m_BorrowFrom.empty())
    {
        auto more = std::make_shared<std::vector<size_t>>();
        closure.m_BorrowSource.reset();
        for (size_t i = 0; i < closure.m_Parameters.size(); ++i)
        {
            if (!closure.m_Parameters[i].m_Type.ContainsBorrow())
            {
                continue;
            }
            if (!closure.m_BorrowSource)
            {
                closure.m_BorrowSource = i;
            }
            else
            {
                more->push_back(i);
            }
        }
        closure.m_BorrowSourcesMore = more->empty() ? nullptr : std::move(more);
    }
    if (closure.m_Result.ContainsBorrow() && !closure.m_BorrowSource && !closure.m_InferClosureResult)
    {
        ValidateClosureBorrowResult(m_S, closure, closure.m_Result);
        if (Aborted())
        {
            return;
        }
    }
    if (closure.m_AsyncFunction && !closure.m_AsyncOp && !closure.m_InferClosureResult &&
        (closure.m_Result.m_Form != Type::Form::Named || !closure.m_Result.m_Name.Empty()))
    {
        AsyncSignature(closure);
        if (Aborted())
        {
            return;
        }
    }
    InferClosure(closure, k_InferredOut, k_FilledParams);
    if (Aborted())
    {
        return;
    }
    e->m_Kind = Expr::Kind::Initializer;
    e->m_Text.clear();
    e->m_FieldNames.clear();
    e->m_Args.clear();
    for (size_t i = 0; i < closure.m_ClosureCaptures.size(); ++i)
    {
        const auto& c = closure.m_ClosureCaptures[i];
        auto name = k_SourcePlace(sources[i]);
        if (c.m_Moved && !sources[i].m_Type.Copyable())
        {
            auto moved = MakeExpr();
            moved->m_Kind = Expr::Kind::Move;
            moved->m_Text = "move";
            moved->m_Span = e->m_Span;
            moved->m_InferredCapture = inferredMoves[i];
            moved->m_Args.push_back(std::move(name));
            e->m_FieldNames.push_back(c.m_Name);
            e->m_Args.push_back(std::move(moved));
            continue;
        }
        if (c.m_ByCopy && c.m_Reborrow != 0)
        {
            auto deref = MakeExpr();
            deref->m_Kind = Expr::Kind::Dereference;
            deref->m_Text = "*";
            deref->m_Span = e->m_Span;
            deref->m_Args.push_back(std::move(name));
            auto borrow = MakeExpr();
            borrow->m_Kind = Expr::Kind::Borrow;
            borrow->m_Text = c.m_Reborrow == 2 ? "&mut" : "&";
            borrow->m_Span = e->m_Span;
            borrow->m_Args.push_back(std::move(deref));
            e->m_FieldNames.push_back(c.m_Name);
            e->m_Args.push_back(std::move(borrow));
            continue;
        }
        if (c.m_ByCopy)
        {
            e->m_FieldNames.push_back(c.m_Name);
            e->m_Args.push_back(std::move(name));
            continue;
        }
        auto borrow = MakeExpr();
        borrow->m_Kind = Expr::Kind::Borrow;
        borrow->m_Text = EnvTypeFieldMutable(envType, i) ? "&mut" : "&";
        borrow->m_Span = e->m_Span;
        borrow->m_Args.push_back(std::move(name));
        e->m_FieldNames.push_back(c.m_Name);
        e->m_Args.push_back(std::move(borrow));
    }
    Expression(e, envType);
    if (Aborted())
    {
        return;
    }
    // HX1.4: a borrowing closure literal is never an owning `own Fn..` value (an array
    // literal slot took its env as the fat owner's bits); `new fn [..]` makes one.
    if (expected && expected->OwnedClosure())
    {
        FailNonthrowing(m_S, "E0102",
                        "expected " + Display(*expected) +
                            ", found a closure that borrows its captures; note: write `new fn [..] "
                            "(..) { .. }`",
                        e->m_Span);
        return;
    }
}
auto Checker::MutatingMethod(const Type& type, const std::string& name) -> bool
{
    // The built-in array accessors (`len`, `slice`) read.
    if (type.m_Form == Type::Form::Array && ArrayMethod(type, name))
    {
        return false;
    }
    if (type.m_Form != Type::Form::Named)
    {
        return true;
    }
    const auto k_Found = m_Program.m_Structures->find(type.m_Name.Str());
    if (k_Found == m_Program.m_Structures->end())
    {
        return true;
    }
    const auto* named = k_Found->second->m_InstanceOf ? k_Found->second->m_InstanceOf : k_Found->second;
    for (const auto& target : m_Program.m_Units)
    {
        if (target->m_Module.m_Name != named->m_ModuleName)
        {
            continue;
        }
        for (const auto& f : target->m_Module.m_Functions)
        {
            if (f.m_Name == named->m_Name + '.' + name && !f.m_Parameters.empty() && f.m_Parameters[0].m_Name == "self")
            {
                return f.m_Parameters[0].m_Type.m_Form == Type::Form::MutableReference;
            }
        }
        for (const auto& fp : target->m_Module.m_SynthesizedMethods)
        {
            if (fp->m_Name == named->m_Name + '.' + name && !fp->m_Parameters.empty() &&
                fp->m_Parameters[0].m_Name == "self")
            {
                return fp->m_Parameters[0].m_Type.m_Form == Type::Form::MutableReference;
            }
        }
    }
    return true;
}
auto Checker::EnvTypeFieldMutable(const Type& env, size_t i) -> bool
{
    return m_Program.m_Structures->at(env.m_Name.Str())->m_Fields.at(i).m_Type.m_Form == Type::Form::MutableReference;
}
// Lossless widening is implicit: same signedness to wider, or unsigned to a wider signed
// type (SO.2 D935: `u8` -> `i16`). Narrowing and signed -> unsigned keep `as`.
auto Checker::Widens(const Type& from, const Type& to) -> bool
{
    return from.Integer() && to.Integer() && from.Bits() < to.Bits() &&
           (from.SignedInt() == to.SignedInt() || to.SignedInt());
}
auto Checker::IndexWidens(const Type& from, const Type& to) -> bool
{
    return to.m_Form == Type::Form::Named && to.m_Name == "usize" && from.m_Form == Type::Form::Named &&
           (from.m_Name == "u8" || from.m_Name == "u16" || from.m_Name == "u32");
}
void Checker::CheckIndexOperand(E& idx)
{
    const struct Guard
    {
        bool& m_Flag;
        bool m_Prev;
        ~Guard()
        {
            m_Flag = m_Prev;
        }
    } k_Guard{m_AllowIndexWidening, m_AllowIndexWidening};
    m_AllowIndexWidening = true;
    Expression(idx, Type{"usize"});
}
// This diagnostic precedes payload checking. Inspect literals and existing
// bindings without invoking expression() or committing another diagnostic.
auto Checker::FieldMayMatch(const Expr& value, const Type& field) const -> bool
{
    if (value.m_Kind == Expr::Kind::Null)
    {
        return field.m_Form == Type::Form::Optional;
    }
    const Type* target = &field;
    while (target->m_Form == Type::Form::Optional)
    {
        target = target->m_Element.get();
    }
    const auto& expected = *target;
    const bool k_Negative = value.m_Kind == Expr::Kind::Unary && value.m_Text == "-";
    const auto& number = k_Negative ? *value.m_Args[0] : value;
    if (number.m_Kind == Expr::Kind::Float ||
        (number.m_Kind == Expr::Kind::Integer && number.m_Literal == Expr::Literal::Number && expected.Floating()))
    {
        return expected.Floating() && FloatingLiteralValue(m_Program, number, expected, nullptr).has_value();
    }
    if (number.m_Kind == Expr::Kind::Integer)
    {
        if (k_Negative && number.m_Literal != Expr::Literal::Number)
        {
            return false;
        }
        switch (number.m_Literal)
        {
        case Expr::Literal::Number:
            return expected.Integer() && IntegerLiteralValue(number, expected, k_Negative, nullptr).has_value();
        case Expr::Literal::Text:
            return expected.StringView();
        case Expr::Literal::Char:
            return expected.Character();
        case Expr::Literal::Byte:
            return expected.m_Name == "u8" || Widens(Type{"u8"}, expected);
        case Expr::Literal::Bytes:
        case Expr::Literal::CText:
        case Expr::Literal::WText:
        case Expr::Literal::DirEntries:
            return false;
        }
    }
    if (value.m_Kind == Expr::Kind::Boolean)
    {
        return expected.m_Name == "bool";
    }
    const auto k_Accepts = [&](const Type& actual)
    {
        return actual == field || actual == expected || Widens(actual, expected);
    };
    if (value.m_Kind == Expr::Kind::Call && !m_Scopes.HasLocalRoot(value.m_Text))
    {
        const auto k_Fn = m_Functions.find(value.m_Text);
        return k_Fn != m_Functions.end() && k_Fn->second->m_Generics.empty() && k_Accepts(k_Fn->second->m_Result);
    }
    if (value.m_Kind == Expr::Kind::Name)
    {
        for (auto it = m_Scopes.ReverseBegin(); it != m_Scopes.ReverseEnd(); ++it)
        {
            if (const auto k_Found = it->find(value.m_Text); k_Found != it->end())
            {
                const auto& actual = k_Found->second.m_Type;
                return actual.Copyable() && k_Accepts(actual);
            }
        }
    }
    return false; // a speculative check could change inference or issue another error
}
// A qualified constructor has already resolved through its module or alias.
// Only a contextual .tag can acquire different identities in the two arms.
auto Checker::VariantPayload(const Expr& e, const Type& arm, const Enumeration* declared) const -> bool
{
    if (arm.m_Form != Type::Form::Named)
    {
        return false;
    }
    const auto k_Found = m_Program.m_Enumerations->find(arm.m_Name);
    if (k_Found == m_Program.m_Enumerations->end())
    {
        return false;
    }
    const auto* candidate = k_Found->second;
    if (!e.m_Text.starts_with('.') && (!declared || (declared != candidate && declared != candidate->m_InstanceOf)))
    {
        return false;
    }
    const auto k_Name = e.m_Text.substr(e.m_Text.find_last_of('.') + 1);
    const auto k_Tag = std::ranges::find(candidate->m_Variants, k_Name, &Variant::m_Name);
    if (k_Tag == candidate->m_Variants.end() || k_Tag->m_Inactive || k_Tag->m_Fields.size() != e.m_FieldNames.size())
    {
        return false;
    }
    std::set<std::string_view> seen;
    for (size_t i = 0; i < e.m_FieldNames.size(); ++i)
    {
        const auto& field = e.m_FieldNames[i];
        const auto k_It = std::ranges::find(k_Tag->m_Fields, field, &Field::m_Name);
        if (!seen.insert(field).second || k_It == k_Tag->m_Fields.end() ||
            (!k_It->m_PublicSymbol && candidate->m_ModuleName != m_Module.m_Name) ||
            !FieldMayMatch(*e.m_Args[i], k_It->m_Type))
        {
            return false;
        }
    }
    return true;
}
auto Checker::MatchesPayload(const Expr& e, const Type& arm) -> bool
{
    // A bare literal took the default i32 because Result itself is not
    // numeric. Check its actual value, including the sign, for each arm.
    const auto k_Literal = [](const Expr& value)
    {
        return value.m_Kind == Expr::Kind::Integer && value.m_Literal == Expr::Literal::Number;
    };
    if (arm.Integer() && e.m_Constant &&
        (k_Literal(e) || (e.m_Kind == Expr::Kind::Unary && e.m_Text == "-" && k_Literal(*e.m_Args[0]))))
    {
        return *e.m_Constant >= Minimum(arm) && *e.m_Constant <= Maximum(arm);
    }
    return arm.m_Name != "void" && (e.m_Type == arm || Widens(e.m_Type, arm));
}
auto Checker::CastFits(const Expr& e, const Type& target) -> bool
{
    if (e.m_Constant)
    {
        const auto k_N = *e.m_Constant;
        if (target.Integer())
        {
            return k_N >= Minimum(target) && k_N <= Maximum(target);
        }
        if (target.Half())
        {
            return !std::isinf(IntegerToFloating(k_N, target));
        }
        return target.m_Name != "f32" || (k_N < F32OverflowInteger() && k_N > -F32OverflowInteger());
    }
    if (e.m_FloatingConstant)
    {
        const auto k_N = *e.m_FloatingConstant;
        if (target.Integer())
        {
            return FloatingInIntegerRange(k_N, target);
        }
        if (target.m_Name == "f16" || target.m_Name == "bf16")
        {
            // IEEE-754 RNE overflow midpoints (exact in f64), matching NumericOperations.cpp.
            const double k_Overflow = target.m_Name == "f16" ? 65520.0 : 0x1.ffp127;
            return !std::isfinite(k_N) || std::abs(k_N) < k_Overflow;
        }
        return target.m_Name == "f64" || !std::isfinite(k_N) || std::abs(k_N) <= std::numeric_limits<float>::max();
    }
    return true;
}
// The checker can diagnose just an operand, e.g. the x in -x or x+1.
// Never attach a conversion to that operand in place of the whole RHS.
auto Checker::WholeConversion(Span span) const -> bool
{
    constexpr std::string_view k_Space = " \t\r\n";
    const std::string_view k_Text = m_S.m_Text;
    const auto k_Before = k_Text.substr(0, span.m_Start).find_last_not_of(k_Space);
    const auto k_After = k_Text.find_first_not_of(k_Space, span.m_End);
    if (k_Before == k_Text.npos || k_After == k_Text.npos ||
        std::string_view(";,)]}").find(k_Text[k_After]) == k_Text.npos)
    {
        return false;
    }
    if (k_Text[k_Before] == '=')
    {
        return k_Before == 0 || std::string_view("=!<>+-*/%&|^").find(k_Text[k_Before - 1]) == k_Text.npos;
    }
    return std::string_view("(,[:").find(k_Text[k_Before]) != k_Text.npos ||
           k_Text.substr(0, k_Before + 1).ends_with("return");
}
auto Checker::ReturnBorrowInput(const Expr& e) const -> bool
{
    const auto* base = &e;
    while (base->m_Kind == Expr::Kind::Member || base->m_Kind == Expr::Kind::Index ||
           base->m_Kind == Expr::Kind::Dereference)
    {
        base = base->m_Args.front().Get();
    }
    if (!m_CurrentFunction || base->m_Kind != Expr::Kind::Name || !base->m_Type.Reference())
    {
        return false;
    }
    const auto& f = *m_CurrentFunction;
    const auto k_Input = [&](size_t i)
    {
        return i < f.m_Parameters.size() && f.m_Parameters[i].m_Symbol == base->m_Symbol;
    };
    return (f.m_BorrowSource && k_Input(*f.m_BorrowSource)) ||
           (f.m_BorrowSourcesMore && std::ranges::any_of(*f.m_BorrowSourcesMore, k_Input));
}
void Checker::RejectMismatch(const E& value, const Type& target, const std::string& message, bool constructor,
                             const Enumeration* declared)
{
    const auto& e = *value;
    const bool k_Direct = &value == m_CastSite.m_Slot;
    const bool k_Returning = k_Direct && !m_CastSite.m_Callee;
    const auto k_Span = e.m_Span;
    const bool k_Wrap = target.m_Form == Type::Form::Result;
    auto diagnostic = DiagnosticRules::Error(
        m_S, constructor ? DiagnosticRules::k_ResultConstructor : DiagnosticRules::k_TypeMismatch, k_Span, message,
        k_Wrap ? "construct-result" : "convert",
        k_Wrap ? "Choose ok for a success value or err for a failure value."
               : "Check the expected type and the value supplied here.");
    if (!diagnostic.m_Facts || k_Span.m_Start >= k_Span.m_End || k_Span.m_End > m_S.m_Text.size())
    {
        RecordStop(m_S, std::move(diagnostic));
        return;
    }
    auto& reviews = diagnostic.m_Facts->m_Reviews;
    const auto k_Offer = [&](const std::string& title, const std::string& prefix, const std::string& suffix = {})
    {
        const auto k_Hash =
            reviews.empty() ? (m_Program.m_CheckIndex ? m_Program.m_CheckIndex->EditHash(m_S) : Sha256Hex(m_S.m_Text))
                            : reviews.front().m_OriginalSha256;
        auto& fix = reviews.emplace_back(title, m_S.m_Path, k_Hash);
        if (!prefix.empty())
        {
            fix.m_Edits.push_back({{k_Span.m_Start, k_Span.m_Start}, prefix});
        }
        if (!suffix.empty())
        {
            fix.m_Edits.push_back({{k_Span.m_End, k_Span.m_End}, suffix});
        }
    };
    if (k_Wrap)
    {
        // A plain return transfers an existing owner. In other contexts
        // wrapping it would still need a separate move decision.
        if (!constructor && e.m_IsPlace && !e.m_Type.Copyable() && (!k_Returning || !ReturnMovePlace(e)))
        {
            RecordStop(m_S, std::move(diagnostic));
            return;
        }
        const auto k_Accepts = [&](const Type& arm)
        {
            return constructor ? VariantPayload(e, arm, declared) : MatchesPayload(e, arm);
        };
        // A keyword can touch the original punctuation in return(x),
        // return-1 or return.tag. Keep the new constructor a separate
        // token without changing existing spaces or comments.
        const char k_Previous = k_Span.m_Start == 0 ? ' ' : m_S.m_Text[k_Span.m_Start - 1];
        const bool k_Separate = k_Previous == '_' || std::isalnum(static_cast<unsigned char>(k_Previous));
        if (k_Accepts(*target.m_Element))
        {
            k_Offer("Wrap in 'ok(...)'", k_Separate ? " ok(" : "ok(", ")");
        }
        if (k_Accepts(*target.m_Error))
        {
            k_Offer("Wrap in 'err(...)'", k_Separate ? " err(" : "err(", ")");
        }
    }
    else if (e.m_Kind == Expr::Kind::Name || e.m_Kind == Expr::Kind::Member || e.m_Kind == Expr::Kind::Index ||
             e.m_Kind == Expr::Kind::Integer || e.m_Kind == Expr::Kind::Float || e.m_Kind == Expr::Kind::Boolean ||
             (e.m_Kind == Expr::Kind::Call && !m_OperatorMethods.contains(e.NodeId())) ||
             e.m_Kind == Expr::Kind::MethodCall || e.m_Kind == Expr::Kind::PointerMethod ||
             e.m_Kind == Expr::Kind::Length)
    {
        if (target.Numeric() && e.m_Type.Numeric() && WholeConversion(k_Span) && CastFits(e, target))
        {
            k_Offer("Convert to " + target.m_Name + " with 'as'", {}, " as " + target.m_Name);
        }
        else if (target.Reference() && *target.m_Element == e.m_Type && !e.m_PackedAlign && !e.m_BitWidth &&
                 ForeignRoot(e) < 0)
        {
            const bool k_Temporary = k_Direct && m_CastSite.m_Callee && !m_CastSite.m_Callee->m_Result.ContainsBorrow();
            const bool k_Leaves = m_CastSite.m_Returned && m_Result.ContainsBorrow();
            if ((!k_Leaves || ReturnBorrowInput(e)) && (e.m_IsPlace || k_Temporary))
            {
                if (target.m_Form == Type::Form::SharedReference)
                {
                    k_Offer("Borrow with '&'", "&");
                }
                else if (e.m_IsPlace && e.m_MutablePlace)
                {
                    k_Offer("Borrow mutably with '&mut'", "&mut ");
                }
            }
        }
        else if (e.m_Type.Reference() && *e.m_Type.m_Element == target && target.Copyable())
        {
            k_Offer("Dereference with '*'", "*");
        }
    }
    RecordStop(m_S, std::move(diagnostic));
}
void Checker::Coerce(E& e, const Type& target)
{
    if (e.Get() == m_CastSite.m_Value && e->m_Kind == Expr::Kind::Cast && e->m_Type == target &&
        e->m_Args.size() == 1 && e->m_Args[0]->m_Span.m_End < e->m_Span.m_End &&
        (e->m_Args[0]->m_Type == target || Widens(e->m_Args[0]->m_Type, target)) &&
        !(e->m_Args[0]->m_Kind == Expr::Kind::Unary && e->m_Args[0]->m_Text == "~" && e->m_Args[0]->m_Type.Integer() &&
          !e->m_Args[0]->m_Type.SignedInt() && target.Integer() && e->m_Args[0]->m_Type != target))
    {
        e->m_RedundantCast = true;
    }
    if (e->m_Type == target || MatchDefaultSelfTypes(e->m_Type, target))
    {
        return;
    }
    if (Widens(e->m_Type, target) || (m_AllowIndexWidening && IndexWidens(e->m_Type, target)))
    {
        if (e->m_Kind == Expr::Kind::Unary && e->m_Text == "~" && e->m_Type.Integer() && !e->m_Type.SignedInt() &&
            target.Integer())
        {
            FailNonthrowing(m_S, "E0102",
                            "cannot implicitly widen bitwise complement '~' from '" + DisplayType(e->m_Type) +
                                "' to '" + DisplayType(target) + "'; write '(~x) as " + DisplayType(target) +
                                "' to zero-extend after inverting or '~(x as " + DisplayType(target) +
                                ")' to widen before inverting",
                            e->m_Span);
            return;
        }
        auto cast = MakeExpr();
        cast->m_Kind = Expr::Kind::Cast;
        cast->m_Type = target;
        cast->m_CastType = target;
        cast->m_Span = e->m_Span;
        cast->m_Constant = e->m_Constant;
        cast->m_Args.push_back(std::move(e));
        e = std::move(cast);
        return;
    }
    // `T*` -> `const T*` widens implicitly (history.md#raw-memory Types, like `&mut` -> `&`);
    // one level only (`T**` stays distinct from `const T**`). Same `ptr` in the IR: a retype.
    if (e->m_Type.m_Form == Type::Form::Pointer && target.m_Form == Type::Form::ConstPointer &&
        *e->m_Type.m_Element == *target.m_Element)
    {
        e->m_Type = target;
        return;
    }
    if (e->m_Type.m_Form == target.m_Form && e->m_Type.m_Element && target.m_Element &&
        e->m_Type.m_Element->FnInterface() && target.m_Element->FnInterface() &&
        e->m_Type.m_Element->FnInterfaceTransfer() && !target.m_Element->FnInterfaceTransfer())
    {
        const auto& from = *e->m_Type.m_Element;
        const auto& to = *target.m_Element;
        const auto k_KindOf = [](const Type& t)
        {
            return t.m_Name.Str().substr(0, t.m_Name.Str().find('('));
        };
        if (k_KindOf(from) == k_KindOf(to) && from.m_Params && to.m_Params && *from.m_Params == *to.m_Params &&
            *from.m_Element == *to.m_Element)
        {
            e->m_Type = target;
            return;
        }
    }
    if (e->m_Type.ShareQualifiedInterfaceRef() && target.m_Form == Type::Form::SharedReference &&
        target.InterfaceReference() && !target.ShareQualifiedInterfaceRef() && !target.m_Element->FnInterface() &&
        e->m_Type.m_Element->m_Name == target.m_Element->m_Name)
    {
        e->m_Type = target;
        return;
    }
    if (target.ShareQualifiedInterfaceRef() && e->m_Type.m_Form == Type::Form::SharedReference &&
        e->m_Type.InterfaceReference() && !e->m_Type.ShareQualifiedInterfaceRef() &&
        !e->m_Type.m_Element->FnInterface() && e->m_Type.m_Element->m_Name == target.m_Element->m_Name)
    {
        std::string msg = "cannot upgrade `" + Display(e->m_Type) + "` to `" + Display(target) +
                          "`: this interface reference does not retain a `Share` guarantee; retain `" +
                          Display(target) + "` where the concrete reference is erased";
        if (e->m_Kind == Expr::Kind::Name && e->m_Symbol >= 0)
        {
            if (const SymbolReference* decl = m_Symbols.DeclarationFor(e->m_Symbol);
                decl && decl->m_Declaration.m_Start < decl->m_Declaration.m_End &&
                decl->m_Declaration.m_End <= m_S.m_Text.size() &&
                (decl->m_Target.empty() || decl->m_Target == m_S.m_Path))
            {
                auto diagnostic = DiagnosticRules::Error(
                    m_S, DiagnosticRules::k_ShareBound, e->m_Span, std::move(msg), "share-interface-upgrade",
                    "Retain `" + Display(target) + "` where the concrete reference is erased.");
                if (diagnostic.m_Facts)
                {
                    diagnostic.m_Facts->m_Place = e->m_Text;
                    diagnostic.m_Facts->m_Origin.push_back(
                        {"binding", m_S.Locate(decl->m_Declaration),
                         "this binding has type `" + Display(e->m_Type) + "` without a `Share` guarantee"});
                }
                RecordStop(m_S, std::move(diagnostic));
                return;
            }
        }
        FailNonthrowing(m_S, "E0863", std::move(msg), e->m_Span);
        return;
    }
    if (target.OwnedClosure() && e->m_Type.m_Form == Type::Form::Owner && !e->m_Type.OwnedClosure())
    {
        OwnedClosureCoercion(e, target);
        return;
    }
    if (IsOwnedInterfaceType(target) && !target.OwnedClosure() && e->m_Type.m_Form == Type::Form::Owner &&
        !IsOwnedInterfaceType(e->m_Type))
    {
        OwnedInterfaceCoercion(e, target);
        return;
    }
    if (target.OwnedClosure() && e->m_Type.FnPointer())
    {
        FnInterfaceCoercion(e, target);
        return;
    }
    // R4d d1: `&T` -> `&I` (spec 11 Object safety); `&mut I` -> `&I` stays a mismatch (a
    // receiver call through it is fine).
    if (target.InterfaceReference() && e->m_Type.Reference() && !e->m_Type.InterfaceReference() && !e->m_Type.Slice())
    {
        if (target.m_Element->FnInterface())
        {
            FnInterfaceCoercion(e, target);
            return;
        }
        if (IsOwnedInterfaceType(*e->m_Type.m_Element) && !e->m_Type.m_Element->OwnedClosure())
        {
            if (target.ShareQualifiedInterfaceRef() &&
                e->m_Type.m_Element->m_Element->m_Name == target.m_Element->m_Name)
            {
                FailNonthrowing(m_S, "E0863",
                                "expected " + Display(target) + ", found " + Display(e->m_Type) +
                                    ": an owned interface value does not retain a `Share` guarantee",
                                e->m_Span);
                return;
            }
            if (*e->m_Type.m_Element->m_Element != *target.m_Element)
            {
                RejectMismatch(e, target, "expected " + Display(target) + ", found " + Display(e->m_Type));
                return;
            }
            if (target.m_Form == Type::Form::MutableReference && e->m_Type.m_Form != Type::Form::MutableReference)
            {
                FailNonthrowing(m_S, "E0102",
                                "expected " + Display(target) + ", found " + Display(e->m_Type) +
                                    ": a shared reference cannot give exclusive access",
                                e->m_Span);
                return;
            }
            auto cast = MakeExpr();
            cast->m_Kind = Expr::Kind::Cast;
            cast->m_Type = target;
            cast->m_CastType = target;
            cast->m_Span = e->m_Span;
            cast->m_Args.push_back(std::move(e));
            e = std::move(cast);
            return;
        }
        InterfaceCoercion(e, target);
        return;
    }
    // D2.4 (L-DX.1): `&mut T` -> `&T` is a shared reborrow `&*e` at known non-generic
    // targets (including `SliceMut<T>` -> `Slice<T>`). The borrow checker then freezes
    // writes through the mutable reference while the shared one lives (`E0202`).
    // `&mut I` -> `&I` stays a mismatch (R4d d1; receiver calls work through `&mut I`).
    if (e->m_Type.m_Form == Type::Form::MutableReference && target.m_Form == Type::Form::SharedReference &&
        *e->m_Type.m_Element == *target.m_Element && !target.InterfaceReference())
    {
        auto dereference = MakeExpr();
        dereference->m_Kind = Expr::Kind::Dereference;
        dereference->m_Span = e->m_Span;
        dereference->m_Type = *e->m_Type.m_Element;
        dereference->m_IsPlace = true;
        dereference->m_MutablePlace = true;
        dereference->m_Args.push_back(std::move(e));
        auto borrow = MakeExpr();
        borrow->m_Kind = Expr::Kind::Borrow;
        borrow->m_Text = "&";
        borrow->m_Span = dereference->m_Span;
        borrow->m_Type = target;
        borrow->m_Args.push_back(std::move(dereference));
        e = std::move(borrow);
        return;
    }
    // P1-5: `&String` / `&mut String` -> `StringView`, `&ArrayList<T>` / `&mut ArrayList<T>`
    // -> `Slice<T>`, and `&mut ArrayList<T>` -> `SliceMut<T>` view coercions.
    if (e->m_Type.Reference() && e->m_Type.m_Element)
    {
        const auto k_CoerceViaMethod = [&](const char* method)
        {
            Expr* raw = e.Get();
            const bool k_WasPrechecked = raw->m_Prechecked;
            raw->m_Prechecked = true;
            auto call = MakeExpr();
            call->m_Kind = Expr::Kind::MethodCall;
            call->m_Text = method;
            call->m_Span = e->m_Span;
            call->m_Args.push_back(std::move(e));
            Expression(call, target);
            raw->m_Prechecked = k_WasPrechecked;
            if (Aborted())
            {
                return;
            }
            e = std::move(call);
        };
        if (IsOwnedStringType(*e->m_Type.m_Element) && target.StringView())
        {
            k_CoerceViaMethod("view");
            return;
        }
        if (target.m_Element && target.m_Element->m_Form == Type::Form::Array &&
            target.m_Element->m_Length == Type::k_Unsized && target.m_Element->m_Element)
        {
            if (const Type* elem = ArrayListElement(*e->m_Type.m_Element);
                elem && *elem == *target.m_Element->m_Element)
            {
                if (target.m_Form == Type::Form::SharedReference)
                {
                    k_CoerceViaMethod("as_slice");
                    return;
                }
                if (target.m_Form == Type::Form::MutableReference && e->m_Type.m_Form == Type::Form::MutableReference)
                {
                    k_CoerceViaMethod("as_mut_slice");
                    return;
                }
            }
        }
    }
    std::string advice;
    if (target.Numeric() && e->m_Type.Numeric())
    {
        advice = "; use an explicit checked 'as' conversion";
    }
    else if (e->m_Type.m_Form == Type::Form::Optional && target.m_Form != Type::Form::Optional)
    {
        advice = "; access the optional payload with if let or the null-default operator";
    }
    RejectMismatch(e, target, "expected " + Display(target) + ", found " + Display(e->m_Type) + advice);
}
auto Checker::Integer(const Expr& e, const Type& t, bool negative) -> Wide
{
    if (const auto k_Value = IntegerLiteralValue(e, t, negative, &m_S))
    {
        return *k_Value;
    }
    SetThreadBail(BailKind::Stop);
    return Wide{0};
}
// c7 slice 5 (D738): may `e` be checked before its sibling literal, with no expected type?
// Yes when it holds no untyped number literal, or when it is (a member of) a call to a
// generic fn whose result is a projection `T.Output` (its type comes from a conformance,
// never from literal defaulting; `scale(v, 3.0).x != 6.0`).
auto Checker::CheckableFirst(const E& e) -> bool
{
    const auto k_UnboundParam = [&](this const auto& self, const Type& t) -> bool
    {
        if (t.m_Form == Type::Form::Parameter)
        {
            bool active = false;
            EachNamedParameter(ActiveTypeParameters(m_Program), t.m_Name.Str(),
                               [&](const GenericParam& p)
                               {
                                   if (t.m_ParameterScope.Empty() || p.m_Type.m_ParameterScope == t.m_ParameterScope)
                                   {
                                       active = true;
                                   }
                               });
            return !active;
        }
        if (t.m_Traits && t.m_Traits->m_Parametric)
        {
            auto [_, args] = InstanceParts(t);
            if (!args || std::ranges::any_of(*args,
                                             [&](const Type& a)
                                             {
                                                 return self(a);
                                             }))
            {
                return true;
            }
        }
        if (t.m_Args)
        {
            for (const auto& arg : *t.m_Args)
            {
                if (arg.m_Value || self(arg.m_Type))
                {
                    return true;
                }
            }
        }
        if (t.m_Form == Type::Form::Array && t.m_LengthExpr)
        {
            return true;
        }
        if (t.m_Element && self(*t.m_Element))
        {
            return true;
        }
        if (t.m_Error && self(*t.m_Error))
        {
            return true;
        }
        if (t.m_Params)
        {
            for (const auto& param : *t.m_Params)
            {
                if (self(param))
                {
                    return true;
                }
            }
        }
        return false;
    };
    const auto k_ConcreteHint = [&](const E& x) -> bool
    {
        auto h = Hint(x);
        if (Aborted())
        {
            return false;
        }
        return h && !k_UnboundParam(*h);
    };
    // FR-889: only unguided untyped literals must wait for a sibling literal (e.g. `1 + 2 == 3.0`,
    // `id(2) == 2.0`). A literal inside a call/method call with a concrete Hint (like `half(4)` in
    // `same(half(4)) == 4`) is already typed by that callee, and arithmetic/bitwise binary ops are
    // typed as soon as one operand has no unguided literal (e.g. `same(half(4)) + 1 == 5`).
    const auto k_HasUnguidedNumber = [&](this const auto& self, const E& x) -> bool
    {
        if (x->m_Kind == Expr::Kind::Float ||
            (x->m_Kind == Expr::Kind::Integer && x->m_Literal == Expr::Literal::Number) ||
            x->m_Kind == Expr::Kind::Match)
        {
            return true;
        }
        if (x->m_Kind == Expr::Kind::Cast)
        {
            return false;
        }
        if (x->m_Kind == Expr::Kind::Call || x->m_Kind == Expr::Kind::MethodCall)
        {
            if (k_ConcreteHint(x))
            {
                return false;
            }
            if (Aborted())
            {
                return true;
            }
        }
        if (x->m_Kind == Expr::Kind::Binary && x->m_Args.size() == 2)
        {
            const auto& op = x->m_Text;
            if (op == "<<" || op == ">>")
            {
                return self(x->m_Args[0]);
            }
            if (op != "&&" && op != "||" && op != "==" && op != "!=" && op != "<" && op != "<=" && op != ">" &&
                op != ">=" && op != "??")
            {
                return self(x->m_Args[0]) && self(x->m_Args[1]);
            }
        }
        return std::ranges::any_of(x->m_Args,
                                   [&](const E& a)
                                   {
                                       return self(a);
                                   });
    };
    if (!k_HasUnguidedNumber(e))
    {
        return !Aborted();
    }
    if (Aborted())
    {
        return false;
    }
    const Expr* base = e.Get();
    while ((base->m_Kind == Expr::Kind::Member || base->m_Kind == Expr::Kind::Dereference ||
            base->m_Kind == Expr::Kind::Borrow || base->m_Kind == Expr::Kind::Move) &&
           !base->m_Args.empty())
    {
        base = base->m_Args[0].Get();
    }
    if (base->m_Kind != Expr::Kind::Call || m_Scopes.HasLocalRoot(base->m_Text))
    {
        return false;
    }
    const auto* f = FindFunction(base->m_Text, base->m_Span);
    if (Aborted() || !f || f->m_Generics.empty())
    {
        return false;
    }
    if (ProjectionParts(f->m_Result))
    {
        return true;
    }
    // D740: `T.Output` of an operator bound resolves to T; keep its D738 behavior.
    return f->m_Result.m_Form == Type::Form::Parameter &&
           std::ranges::any_of(f->m_Generics,
                               [&](const GenericParam& p)
                               {
                                   return p.m_Name == f->m_Result.m_Name &&
                                          std::ranges::any_of(p.m_Interfaces,
                                                              [&](const auto& i)
                                                              {
                                                                  return OutputIsSelf(m_Program, i.second);
                                                              });
                               });
}
auto Checker::Floating(const Expr& e, const Type& target) -> double
{
    if (const auto k_Value = FloatingLiteralValue(m_Program, e, target, &m_S))
    {
        return *k_Value;
    }
    SetThreadBail(BailKind::Stop);
    return 0.0;
}

} // namespace Agni
