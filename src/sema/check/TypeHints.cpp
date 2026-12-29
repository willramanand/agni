#include "sema/CheckerInternal.hpp"
#include "sema/check/CallDefaults.hpp"
#include "sema/inference/NumericPolicy.hpp"
#include "sema/inference/SlotIndex.hpp"

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

namespace Agni
{

namespace
{
static auto SynthesizeCaller(Span span, const Type& callerType, const Function* currentFunction) -> E
{
    auto call = MakeExpr();
    call->m_Kind = Expr::Kind::PointerMethod;
    call->m_Text = "caller_location";
    call->m_Type = callerType;
    call->m_Span = span;
    call->m_LinkName = currentFunction ? currentFunction->m_Name : "<top>";
    call->m_IsPlace = false;
    return call;
}
} // namespace

void Checker::InvalidateHint(const Expr* e) const
{
    if (!e)
    {
        return;
    }
    const uint64_t k_Key = e->NodeId();
    if (!m_HintCache[0].empty())
    {
        m_HintCache[0].erase(k_Key);
    }
    if (!m_HintCache[1].empty())
    {
        m_HintCache[1].erase(k_Key);
    }
}
void Checker::InvalidateHintTree(const Expr& e) const
{
    InvalidateHint(&e);
    for (const auto& arg : e.m_Args)
    {
        if (arg)
        {
            InvalidateHintTree(*arg);
        }
    }
    if (e.m_UpdateBase)
    {
        InvalidateHintTree(*e.m_UpdateBase);
    }
    if (e.m_Count)
    {
        InvalidateHintTree(*e.m_Count);
    }
    for (const auto& arm : e.m_Arms)
    {
        if (!arm)
        {
            continue;
        }
        if (arm->m_Guard)
        {
            InvalidateHintTree(*arm->m_Guard);
        }
        if (arm->m_Expr)
        {
            InvalidateHintTree(*arm->m_Expr);
        }
        if (arm->m_Body)
        {
            InvalidateHintStmt(*arm->m_Body);
        }
        for (const auto& vp : arm->m_Values)
        {
            if (vp.m_Low)
            {
                InvalidateHintTree(*vp.m_Low);
            }
            if (vp.m_High)
            {
                InvalidateHintTree(*vp.m_High);
            }
        }
    }
}
void Checker::InvalidateHintStmt(const Stmt& s) const
{
    if (s.m_Expr)
    {
        InvalidateHintTree(*s.m_Expr);
    }
    if (s.m_Condition)
    {
        InvalidateHintTree(*s.m_Condition);
    }
    if (s.m_Place)
    {
        InvalidateHintTree(*s.m_Place);
    }
    for (const auto& child : s.m_Statements)
    {
        if (child)
        {
            InvalidateHintStmt(*child);
        }
    }
    if (s.m_Body)
    {
        InvalidateHintStmt(*s.m_Body);
    }
    if (s.m_Otherwise)
    {
        InvalidateHintStmt(*s.m_Otherwise);
    }
    if (s.m_Init)
    {
        InvalidateHintStmt(*s.m_Init);
    }
    if (s.m_Increment)
    {
        InvalidateHintStmt(*s.m_Increment);
    }
}
auto Checker::MakeExpr() const -> E
{
    auto out = Agni::MakeExpr();
    // Evict any stale cache entry from a previously freed Expr at this same address.
    InvalidateHint(out.Get());
    return out;
}
auto Checker::MakeCaller(Span span, const Type& callerType) const -> E
{
    auto out = SynthesizeCaller(span, callerType, m_CurrentFunction);
    InvalidateHintTree(*out);
    return out;
}
auto Checker::CloneConstant(const Expr& e, Span span) const -> E
{
    auto out = CloneConstantExpr(e, span);
    InvalidateHintTree(*out);
    return out;
}
void Checker::ClearHintCache()
{
    m_HintCache[0].clear();
    m_HintCache[1].clear();
}
// A generic method's result binds only at the checked call (D468): no hint when it
// mentions the method's parameters.
// A method of a generic struct (D476) whose only generics are the owner's: the receiver's
// instance binds them, so `u.as_mut_ptr().cast<U>()` chains (h2-4a-checks).
auto Checker::MethodHint(const Function* f, const std::optional<Type>& receiver, const TypeArguments* typeArgs)
    -> std::optional<Type>
{
    if (!f)
    {
        return {};
    }
    if (!f->m_Generics.empty() && NeedsSubstitution(f->m_Result))
    {
        if (!receiver || f->m_Parameters.empty())
        {
            return {};
        }
        const GenericSlotPlan k_Plan = BuildGenericSlotPlan(*f, false);
        const bool k_Beta = m_Module.m_LanguageMode == LanguageMode::Beta2026;
        const auto k_ExplicitSlots =
            typeArgs && !typeArgs->empty() ? MapWrittenTypeArgs(k_Plan, typeArgs->size(), k_Beta) : std::nullopt;
        if (f->m_Generics.size() != f->m_OwnerGenerics && !k_ExplicitSlots)
        {
            return {};
        }
        Type pattern = f->m_Parameters[0].m_Type;
        Type told = *receiver;
        while (pattern.Reference() || pattern.m_Form == Type::Form::Owner)
        {
            pattern = *pattern.m_Element;
        }
        while (told.Reference() || told.m_Form == Type::Form::Owner)
        {
            told = *told.m_Element;
        }
        Bindings bound(f->m_Generics.size());
        if (!Unify(*f, pattern, told, bound))
        {
            return {};
        }
        if (k_ExplicitSlots)
        {
            for (size_t i = 0; i < k_ExplicitSlots->size(); ++i)
            {
                const auto& w = (*typeArgs)[i];
                if (w.m_Value || f->m_Generics[(*k_ExplicitSlots)[i]].m_ConstType ||
                    (k_Beta && !w.m_Resolved && w.m_Type.m_Form == Type::Form::Named && w.m_Type.m_Name == "_"))
                {
                    return {};
                }
                bound[(*k_ExplicitSlots)[i]] = ResolveLocalType(m_Program, m_Unit, m_Scopes, w.m_Type, w.m_Span);
                if (Aborted())
                {
                    return {};
                }
            }
        }
        if (MentionsUnbound(*f, f->m_Result, bound))
        {
            return {};
        }
        auto out = Substitute(*f, f->m_Result, bound);
        if (Aborted())
        {
            return {};
        }
        return out;
    }
    return f->m_Result;
}
auto Checker::DerefStepHint(Type cur, Span span) -> std::optional<Type>
{
    while (cur.Reference() || cur.m_Form == Type::Form::Owner)
    {
        if (!cur.m_Element)
        {
            return {};
        }
        cur = *cur.m_Element;
    }
    const Function* read = LookupDerefFn(cur, LangItem::Deref, "deref", span, false);
    if (Aborted() || !read)
    {
        return {};
    }
    auto res = MethodHint(read, cur);
    if (Aborted() || !res || !res->Reference() || !res->m_Element)
    {
        return {};
    }
    return *res->m_Element;
}
auto Checker::MethodCallHint(Type cur, const std::string& method, const TypeArguments* typeArgs, Span span)
    -> std::optional<Type>
{
    for (size_t step = 0;; ++step)
    {
        if (cur.Pointer() && LookupPointerMethodInfo(method))
        {
            const auto k_Out = PointerMethodType(cur, method, typeArgs);
            return Aborted() ? std::nullopt : k_Out;
        }
        if (auto builtin = ArrayMethod(cur, method))
        {
            return builtin;
        }
        if (const auto k_Atomic = AtomicMethodType(cur, method, span))
        {
            return Aborted() ? std::nullopt : k_Atomic;
        }
        if (Aborted())
        {
            return {};
        }
        if (IsIntegerReceiver(cur))
        {
            if (const auto* bits = FindIntegerMethod(method))
            {
                return bits->ResultType(cur);
            }
        }
        if (const auto* math = FindFloatMethod(cur, method))
        {
            return FloatMethodType(cur, *math);
        }
        if (const auto* lanes = FindSimdMethod(cur, method))
        {
            return lanes->ResultType(cur);
        }
        if (method == "eq")
        {
            Type base = cur;
            while (base.Reference() && base.m_Element)
            {
                base = *base.m_Element;
            }
            if (BackedEnumeration(m_Program, base) && !EnumMethod(base, "eq", span) && !Aborted() &&
                !ImplMethod(base, "eq", span, true) && !Aborted())
            {
                return Type{"bool"};
            }
            if (Aborted())
            {
                return {};
            }
        }
        const Field* callee = nullptr;
        if (auto f = MethodOrField(cur, method, span, &callee, false))
        {
            if (Aborted())
            {
                return {};
            }
            return MethodHint(f, cur, typeArgs);
        }
        if (Aborted())
        {
            return {};
        }
        if (callee)
        {
            // D-CI3-2 / FR-705: a call through a callable struct/tuple field.
            Type ft = callee->m_Type;
            while ((ft.Reference() || (ft.m_Form == Type::Form::Owner && !ft.OwnedClosure())) && ft.m_Element)
            {
                ft = *ft.m_Element;
            }
            if (ft.FnPointer() && ft.m_Element)
            {
                return *ft.m_Element;
            }
            if (const auto* bound = FnBounded(ft); bound && bound->m_FnSignature && bound->m_FnSignature->m_Element)
            {
                return *bound->m_FnSignature->m_Element;
            }
            if (ft.FnInterface() && ft.m_Element)
            {
                return *ft.m_Element;
            }
            if (ft.OwnedClosure() && ft.m_Element && ft.m_Element->FnInterface() && ft.m_Element->m_Element)
            {
                return *ft.m_Element->m_Element;
            }
            if (ft.m_Form == Type::Form::Named && m_Program.m_Structures)
            {
                if (const auto k_S = m_Program.m_Structures->find(ft.m_Name);
                    k_S != m_Program.m_Structures->end() && k_S->second && k_S->second->m_Closure)
                {
                    const Function& fn = *k_S->second->m_Closure;
                    if (fn.m_AsyncFunction || fn.m_Result.m_Name.Empty())
                    {
                        return {};
                    }
                    if (!fn.m_Generics.empty() && k_S->second->m_InstanceArgs.size() == fn.m_Generics.size())
                    {
                        Bindings bound(fn.m_Generics.size());
                        for (size_t i = 0; i < fn.m_Generics.size(); ++i)
                        {
                            bound[i] = k_S->second->m_InstanceArgs[i];
                        }
                        auto out = Substitute(fn, fn.m_Result, bound);
                        return Aborted() ? std::nullopt : std::optional<Type>{std::move(out)};
                    }
                    if (NeedsSubstitution(fn.m_Result))
                    {
                        return {};
                    }
                    return fn.m_Result;
                }
            }
            return {};
        }
        if (step >= k_MaxDerefSteps)
        {
            break;
        }
        auto next = DerefStepHint(cur, span);
        if (Aborted() || !next)
        {
            break;
        }
        cur = *next;
    }
    return {};
}
auto Checker::MemberFieldHint(Type cur, const std::string& name, Span span) -> std::optional<Type>
{
    for (size_t step = 0;; ++step)
    {
        while (cur.Reference() || cur.m_Form == Type::Form::Owner)
        {
            cur = *cur.m_Element;
        }
        // A generic call's hint keeps its unsubstituted result (`&T`): the field is
        // known only once the call is checked, so no hint here.
        if (cur.m_Form == Type::Form::Parameter)
        {
            return {};
        }
        if (const auto [k_Member, k_Owner] = ResolveField(cur, name, span, false); k_Member)
        {
            return Aborted() ? std::nullopt : std::optional<Type>{k_Member->m_Type};
        }
        if (Aborted())
        {
            return {};
        }
        if (step >= k_MaxDerefSteps)
        {
            break;
        }
        auto next = DerefStepHint(cur, span);
        if (Aborted() || !next)
        {
            break;
        }
        cur = *next;
    }
    return {};
}
auto Checker::Hint(const E& e) -> std::optional<Type>
{
    const size_t k_Idx = m_InferHint ? 1 : 0;
    const uint64_t k_Key = e->NodeId();
    if (const auto k_Hit = m_HintCache[k_Idx].find(k_Key); k_Hit != m_HintCache[k_Idx].end())
    {
        if (m_VerifyHints && !m_VerifyingHint)
        {
            const struct VerifyGuard
            {
                bool& m_Flag;
                explicit VerifyGuard(bool& f) : m_Flag(f)
                {
                    m_Flag = true;
                }
                ~VerifyGuard()
                {
                    m_Flag = false;
                }
            } k_Guard(m_VerifyingHint);
            const auto k_Fresh = HintUncached(e);
            if (!Aborted() && k_Fresh != k_Hit->second)
            {
                const std::string k_CachedStr = k_Hit->second ? DisplayType(*k_Hit->second) : "<none>";
                const std::string k_FreshStr = k_Fresh ? DisplayType(*k_Fresh) : "<none>";
                FailNonthrowing(m_S, "E9000",
                                "internal error: hint cache mismatch (cached '" + k_CachedStr + "', recomputed '" +
                                    k_FreshStr + "')",
                                e->m_Span);
                return {};
            }
        }
        return k_Hit->second;
    }
    auto out = HintUncached(e);
    if (Aborted())
    {
        return {};
    }
    m_HintCache[k_Idx].insert_or_assign(k_Key, out);
    return out;
}
auto Checker::HintUncached(const E& e) -> std::optional<Type>
{
    const DeprecatedSuppressGuard k_DepGuard(true);
    ValidateQualification(e);
    if (Aborted())
    {
        return {};
    }
    if (e->m_Kind == Expr::Kind::Try)
    {
        if (e->m_Args[0]->m_Kind == Expr::Kind::New)
        {
            return Hint(e->m_Args[0]); // `try new T {..}`: the owner (RF1.l)
        }
        auto inner = Hint(e->m_Args[0]);
        if (Aborted())
        {
            return {};
        }
        return inner && (inner->m_Form == Type::Form::Result || inner->m_Form == Type::Form::Optional)
                   ? std::optional<Type>{*inner->m_Element}
                   : std::optional<Type>{};
    }
    if (e->m_Kind == Expr::Kind::Initializer && e->m_Text == "$tuple")
    {
        return {};
    }
    if ((e->m_Kind == Expr::Kind::Name || e->m_Kind == Expr::Kind::Initializer || e->m_Kind == Expr::Kind::Variant) &&
        !e->m_Text.starts_with('.'))
    {
        const auto k_Dot = e->m_Text.find_last_of('.');
        Module* owner = nullptr;
        const bool k_BareGeneric = k_Dot != std::string::npos && k_Dot != 0 &&
                                   !(e->m_TypeArgs && e->m_TypeArgsOnType) && !e->m_OwnerTypeArgs &&
                                   FindTemplate(m_Program, m_Unit, e->m_Text.substr(0, k_Dot), &owner).second;
        if (k_BareGeneric)
        {
            return {}; // the instance comes from the expected type
        }
        if (e->m_Kind == Expr::Kind::Name && k_Dot != std::string::npos && CEnumMember(e->m_Text, {}).first)
        {
            auto out = ResolveType(m_Program, m_Unit, Type{e->m_Text.substr(0, k_Dot)}, e->m_Span);
            return Aborted() ? std::nullopt : std::optional<Type>{std::move(out)};
        }
        if (auto variant = VariantNamed(e->m_Text, e->m_Span, {}, e.Get()))
        {
            return Aborted() ? std::nullopt : std::optional<Type>{variant->first->m_Type};
        }
        if (Aborted())
        {
            return {};
        }
    }
    if (e->m_Kind == Expr::Kind::New)
    {
        // HX1.4: `new fn [..]` has no written type to read; its owner forms when checked.
        if (e->m_Args[0]->m_Kind == Expr::Kind::Name && e->m_Args[0]->m_Text.starts_with("$closure"))
        {
            return std::nullopt;
        }
        auto value = LiteralType(*e->m_Args[0], {});
        if (Aborted())
        {
            return {};
        }
        return Type::Compose(Type::Form::Owner, std::move(value));
    }
    if (e->m_Kind == Expr::Kind::PlaceValue || e->m_Kind == Expr::Kind::Temporary)
    {
        return e->m_Type;
    }
    if (e->m_Kind == Expr::Kind::Move)
    {
        return Hint(e->m_Args[0]);
    }
    if (e->m_Kind == Expr::Kind::Borrow || e->m_Kind == Expr::Kind::Dereference)
    {
        auto inner = Hint(e->m_Args[0]);
        if (Aborted() || !inner)
        {
            return {};
        }
        if (e->m_Kind == Expr::Kind::Borrow)
        {
            return Type::Compose(e->m_Text == "&mut" ? Type::Form::MutableReference : Type::Form::SharedReference,
                                 *inner);
        }
        return inner->Reference() || inner->Pointer() || inner->m_Form == Type::Form::Owner
                   ? std::optional<Type>{*inner->m_Element}
                   : std::optional<Type>{};
    }
    if (e->m_Kind == Expr::Kind::Boolean)
    {
        return Type{"bool"};
    }
    if (const auto k_Selected = FindVendorRow(*e))
    {
        auto out = VendorType(k_Selected->m_Owner, k_Selected->m_Row.m_Result, e->m_Span);
        return Aborted() ? std::nullopt : std::optional<Type>{std::move(out)};
    }
    if (const auto* row = FindFastMathRole(*e))
    {
        Type t = FastMathType(e); // H7.8 `fast::sin(v).reduce_add()`
        if (Aborted())
        {
            return {};
        }
        if (row->m_Name == "sin_cos")
        {
            auto out = m_Program.m_Navigating ? Type::Tuple({t, t}) : MakeTuple(m_Program, &m_Unit, {t, t}, e->m_Span);
            return Aborted() ? std::nullopt : std::optional<Type>{std::move(out)};
        }
        return t;
    }
    if (CharFromU32(*e))
    {
        return Type::Compose(Type::Form::Optional, Type{"char"});
    }
    if (auto found = IntStatic(*e))
    {
        return Aborted() ? std::nullopt : std::optional<Type>{found->first};
    }
    if (Aborted())
    {
        return {};
    }
    if (auto found = SimdStatic(*e))
    {
        return Aborted() ? std::nullopt : std::optional<Type>{found->first};
    }
    if (Aborted())
    {
        return {};
    }
    if (const auto k_Converted = DistinctConversionType(*e))
    {
        return Aborted() ? std::nullopt : k_Converted;
    }
    if (Aborted())
    {
        return {};
    }
    if (e->m_Kind == Expr::Kind::Call)
    {
        // H2.3a: layout queries are usize, so `size_of<S>() == 24` types the literal.
        const auto k_Query = MemoryIntrinsicName(e->m_Text);
        if (k_Query && (*k_Query == "size_of" || *k_Query == "align_of" || *k_Query == "offset_of"))
        {
            return Type{"usize"};
        }
        if (k_Query && *k_Query == "type_name")
        {
            auto out = StringViewType(m_Program, m_S, e->m_Span);
            return Aborted() ? std::nullopt : std::optional<Type>{std::move(out)};
        }
        else if (k_Query && *k_Query == "type_id")
        {
            auto out = LangItemType(m_Program, LangItem::TypeId, m_S, e->m_Span);
            return Aborted() ? std::nullopt : std::optional<Type>{std::move(out)};
        }
        else if (k_Query && *k_Query == "black_box")
        {
            if (e->m_TypeArgs && e->m_TypeArgs->size() == 1 && !(*e->m_TypeArgs)[0].m_Value)
            {
                auto out = ResolveLocalType(m_Program, m_Unit, m_Scopes, (*e->m_TypeArgs)[0].m_Type,
                                            (*e->m_TypeArgs)[0].m_Span);
                return Aborted() ? std::nullopt : std::optional<Type>{std::move(out)};
            }
            if (!e->m_Args.empty())
            {
                return Hint(e->m_Args[0]);
            }
        }
    }
    if (RetypePrimitive(*e))
    {
        auto out = StringViewType(m_Program, m_S, e->m_Span);
        return Aborted() ? std::nullopt : std::optional<Type>{std::move(out)};
    }
    if (e->m_Kind == Expr::Kind::Call && (RawViewCall(*e) || PayloadlessVariantReceiver(*e) ||
                                          ImportedConstantReceiver(*e) || ConstantReceiver(e->m_Text)))
    {
        return std::nullopt;
    }
    if (e->m_Kind == Expr::Kind::Integer && e->m_Literal == Expr::Literal::Text)
    {
        auto out = StringViewType(m_Program, m_S, e->m_Span);
        return Aborted() ? std::nullopt : std::optional<Type>{std::move(out)};
    }
    if (e->m_Kind == Expr::Kind::Integer && e->m_Literal == Expr::Literal::Bytes)
    {
        return EmbedBytesType();
    }
    if (e->m_Kind == Expr::Kind::Integer && e->m_Literal == Expr::Literal::DirEntries)
    {
        auto out = EmbedDirType(m_Program, m_Unit, e->m_Span);
        return Aborted() ? std::nullopt : std::optional<Type>{std::move(out)};
    }
    if (e->m_Kind == Expr::Kind::Integer && e->m_Literal == Expr::Literal::CText)
    {
        auto out = LangItemType(m_Program, LangItem::CStr, m_S, e->m_Span);
        return Aborted() ? std::nullopt : std::optional<Type>{std::move(out)};
    }
    if (e->m_Kind == Expr::Kind::Integer && e->m_Literal == Expr::Literal::WText)
    {
        auto out = LangItemType(m_Program, LangItem::WStr, m_S, e->m_Span);
        return Aborted() ? std::nullopt : std::optional<Type>{std::move(out)};
    }
    if (e->m_Kind == Expr::Kind::Integer && e->m_Literal != Expr::Literal::Number)
    {
        return Type{e->m_Literal == Expr::Literal::Char ? "char" : "u8"};
    }
    if (e->m_Kind == Expr::Kind::Name)
    {
        if (e->m_DynSlot == Expr::k_FnPointerSlot)
        {
            return e->m_Type;
        }
        // D747: a capturing literal's type is its env ref struct, made when it is checked.
        if (CapturingClosure(e->m_Text, e->m_Span))
        {
            return std::nullopt;
        }
        if (Aborted())
        {
            return {};
        }
        if (AssociatedConstant(*e, false))
        {
            return Aborted() ? std::nullopt : std::optional<Type>{e->m_Type};
        }
        if (Aborted())
        {
            return {};
        }
        if (const auto* named = NamedFunctionValue(e->m_Text, e->m_Span))
        {
            if (Aborted())
            {
                return {};
            }
            RefuseBuiltinReference(*named, e->m_Span);
            if (Aborted())
            {
                return {};
            }
            if (ClosureNeedsInference(*named) || !named->m_Generics.empty())
            {
                return std::nullopt; // D-C369: typed where it is checked
            }
            auto out = FunctionPointerOf(*named, e->m_Span);
            return Aborted() ? std::nullopt : std::optional<Type>{std::move(out)};
        }
        if (Aborted())
        {
            return {};
        }
        if (QualifiedValueEnd(e->m_Text) != std::string::npos)
        {
            return std::nullopt; // `m::C.x`: typed where it is checked (Name case)
        }
        if (!m_Scopes.HasLocalRoot(e->m_Text) && !e->m_TypeArgs)
        {
            if (const GenericParam* p = ConstParameter(m_Program, e->m_Text))
            {
                return *p->m_ConstType;
            }
        }
        if (e->m_Text.find('.') != std::string::npos && m_Scopes.HasLocalRoot(e->m_Text))
        {
            auto dot = e->m_Text.find('.');
            auto rootExpr = MakeExpr();
            rootExpr->m_Kind = Expr::Kind::Name;
            rootExpr->m_Text = e->m_Text.substr(0, dot);
            rootExpr->m_Span = e->m_Span;
            auto base = HintUncached(rootExpr);
            auto begin = dot + 1;
            while (!Aborted() && base)
            {
                dot = e->m_Text.find('.', begin);
                const auto k_MemberName = e->m_Text.substr(begin, dot - begin);
                base = MemberFieldHint(*base, k_MemberName, e->m_Span);
                if (Aborted() || !base || dot == std::string::npos)
                {
                    return Aborted() ? std::nullopt : base;
                }
                begin = dot + 1;
            }
            return {};
        }
        auto bound = Lookup(e->m_Text, e->m_Span);
        return Aborted() ? std::nullopt : std::optional<Type>{std::move(bound.m_Type)};
    }
    if (e->m_Kind == Expr::Kind::Call &&
        (e->m_Text.empty() || (e->m_Text.find('.') == std::string::npos && m_Scopes.HasLocalRoot(e->m_Text))))
    {
        // R4d d2: a call through a fn pointer has the pointer's result type.
        std::optional<Type> callee;
        if (e->m_Text.empty())
        {
            callee = Hint(e->m_Args[0]);
        }
        else
        {
            auto bound = Lookup(e->m_Text, e->m_Span);
            if (!Aborted())
            {
                callee = std::move(bound.m_Type);
            }
        }
        if (Aborted())
        {
            return {};
        }
        if (callee)
        {
            while (callee->Reference() && callee->m_Element)
            {
                callee = *callee->m_Element;
            }
            if (callee->FnPointer() && callee->m_Element)
            {
                return *callee->m_Element;
            }
            if (const auto* bound = FnBounded(*callee);
                bound && bound->m_FnSignature && bound->m_FnSignature->m_Element)
            {
                return *bound->m_FnSignature->m_Element;
            }
            if (callee->FnInterface() && callee->m_Element)
            {
                return *callee->m_Element;
            }
            if (callee->OwnedClosure() && callee->m_Element && callee->m_Element->FnInterface() &&
                callee->m_Element->m_Element)
            {
                return *callee->m_Element->m_Element;
            }
            if (callee->m_Form == Type::Form::Named && m_Program.m_Structures)
            {
                if (const auto k_S = m_Program.m_Structures->find(callee->m_Name);
                    k_S != m_Program.m_Structures->end() && k_S->second && k_S->second->m_Closure)
                {
                    const Function& fn = *k_S->second->m_Closure;
                    if (fn.m_AsyncFunction || fn.m_Result.m_Name.Empty())
                    {
                        return std::nullopt;
                    }
                    if (!fn.m_Generics.empty() && k_S->second->m_InstanceArgs.size() == fn.m_Generics.size())
                    {
                        Bindings bound(fn.m_Generics.size());
                        for (size_t i = 0; i < fn.m_Generics.size(); ++i)
                        {
                            bound[i] = k_S->second->m_InstanceArgs[i];
                        }
                        auto out = Substitute(fn, fn.m_Result, bound);
                        return Aborted() ? std::nullopt : std::optional<Type>{std::move(out)};
                    }
                    if (NeedsSubstitution(fn.m_Result))
                    {
                        return std::nullopt;
                    }
                    return fn.m_Result;
                }
            }
        }
        return std::nullopt;
    }
    if (e->m_Kind == Expr::Kind::Call)
    {
        if (m_Module.m_LanguageMode == LanguageMode::Beta2026 && e->m_ContextualCall)
        {
            return std::nullopt;
        }
        const auto k_Dot = e->m_Text.find_last_of('.');
        if (k_Dot != std::string::npos && m_Scopes.HasLocalRoot(e->m_Text))
        {
            auto object = MakeExpr();
            object->m_Kind = Expr::Kind::Name;
            object->m_Text = e->m_Text.substr(0, k_Dot);
            object->m_Span = e->m_Span;
            auto type = HintUncached(object);
            const auto k_Method = e->m_Text.substr(k_Dot + 1);
            if (!Aborted() && type)
            {
                return MethodCallHint(*type, k_Method, e->m_TypeArgs.get(), e->m_Span);
            }
            return {};
        }
        if (StaticEqCandidate(e))
        {
            const Type k_D = ResolveType(m_Program, m_Unit, Type{e->m_Text.substr(0, e->m_Text.size() - 3)}, e->m_Span);
            if (Aborted())
            {
                return {};
            }
            if (BackedEnumeration(m_Program, k_D) && !EnumMethod(k_D, "eq", e->m_Span) && !Aborted() &&
                !ImplMethod(k_D, "eq", e->m_Span, true) && !Aborted())
            {
                return Type{"bool"};
            }
            if (Aborted())
            {
                return {};
            }
        }
        auto f = FindFunction(e->m_Text, e->m_Span);
        if (Aborted())
        {
            return {};
        }
        if (f && f->m_AsyncFunction && !f->m_Generics.empty())
        {
            // R9 s5: a generic async fn's call is its operation's instance, known only once
            // the checked call binds the parameters.
            return std::nullopt;
        }
        // A generic result binds only at the checked call. Shape hints (`T?` vs a payload)
        // keep the unsubstituted result, but while inferring an outer generic call or when the
        // callee takes explicit `f<..>` arguments we substitute them here.
        if (f && !f->m_Generics.empty() && NeedsSubstitution(f->m_Result))
        {
            const bool k_Beta = m_Module.m_LanguageMode == LanguageMode::Beta2026;
            if (e->m_OwnerTypeArgs)
            {
                const GenericSlotPlan k_OwnerPlan = BuildGenericSlotPlan(*f, true);
                const GenericSlotPlan k_MemberPlan = BuildGenericSlotPlan(*f, false);
                const auto k_OwnerSlots = MapWrittenTypeArgs(k_OwnerPlan, e->m_OwnerTypeArgs->size(), k_Beta);
                const auto k_MemberSlots =
                    e->m_TypeArgs ? MapWrittenTypeArgs(k_MemberPlan, e->m_TypeArgs->size(), k_Beta) : std::nullopt;
                if (k_OwnerSlots && (!e->m_TypeArgs || k_MemberSlots))
                {
                    Bindings explicitBound(f->m_Generics.size());
                    bool all = true;
                    const auto k_Fill = [&](const TypeArguments& written, const std::vector<size_t>& slots)
                    {
                        for (size_t argI = 0; argI < slots.size(); ++argI)
                        {
                            const auto& w = written[argI];
                            if (w.m_Value || f->m_Generics[slots[argI]].m_ConstType ||
                                (k_Beta && !w.m_Resolved && w.m_Type.m_Form == Type::Form::Named &&
                                 w.m_Type.m_Name == "_"))
                            {
                                all = false;
                                return false;
                            }
                            explicitBound[slots[argI]] =
                                w.m_Resolved ? w.m_Type
                                             : ResolveLocalType(m_Program, m_Unit, m_Scopes, w.m_Type, w.m_Span);
                            if (Aborted())
                            {
                                return false;
                            }
                        }
                        return true;
                    };
                    if (!k_Fill(*e->m_OwnerTypeArgs, *k_OwnerSlots) && Aborted())
                    {
                        return {};
                    }
                    if (all && k_MemberSlots && !k_Fill(*e->m_TypeArgs, *k_MemberSlots) && Aborted())
                    {
                        return {};
                    }
                    if (all && !MentionsUnbound(*f, f->m_Result, explicitBound))
                    {
                        auto out = Substitute(*f, f->m_Result, explicitBound);
                        return Aborted() ? std::nullopt : std::optional<Type>{std::move(out)};
                    }
                }
            }
            const GenericSlotPlan k_Plan = BuildGenericSlotPlan(*f, false);
            const auto k_ExplicitSlots =
                !e->m_OwnerTypeArgs && e->m_TypeArgs && !e->m_TypeArgsOnType && f->m_OwnerGenerics == 0
                    ? MapWrittenTypeArgs(k_Plan, e->m_TypeArgs->size(), k_Beta)
                    : std::nullopt;
            if (k_ExplicitSlots)
            {
                Bindings explicitBound(f->m_Generics.size());
                bool all = true;
                for (size_t argI = 0; argI < k_ExplicitSlots->size(); ++argI)
                {
                    const auto& w = (*e->m_TypeArgs)[argI];
                    if (w.m_Value || f->m_Generics[(*k_ExplicitSlots)[argI]].m_ConstType ||
                        (k_Beta && !w.m_Resolved && w.m_Type.m_Form == Type::Form::Named && w.m_Type.m_Name == "_"))
                    {
                        all = false;
                        break;
                    }
                    explicitBound[(*k_ExplicitSlots)[argI]] =
                        ResolveLocalType(m_Program, m_Unit, m_Scopes, w.m_Type, w.m_Span);
                    if (Aborted())
                    {
                        return {};
                    }
                }
                if (all && (!k_Beta || !MentionsUnbound(*f, f->m_Result, explicitBound)))
                {
                    auto out = Substitute(*f, f->m_Result, explicitBound);
                    return Aborted() ? std::nullopt : std::optional<Type>{std::move(out)};
                }
            }
            if (!m_InferHint)
            {
                if (f->m_Result.m_Form != Type::Form::Parameter)
                {
                    return f->m_Result;
                }
                // R8 carry: a bare-parameter result named by an explicit argument
                // (`transmute<const u16*>(x)`) is that type, so a pointer / builtin method
                // on the call result dispatches like one on a local.
                const auto k_Index = ParameterIndex(*f, f->m_Result);
                if (k_Index && !e->m_OwnerTypeArgs && e->m_TypeArgs && !e->m_TypeArgsOnType &&
                    f->m_OwnerGenerics == 0 && *k_Index < e->m_TypeArgs->size() && !ProjectionParts(f->m_Result))
                {
                    const auto& w = (*e->m_TypeArgs)[*k_Index];
                    if (!w.m_Value &&
                        !(k_Beta && !w.m_Resolved && w.m_Type.m_Form == Type::Form::Named && w.m_Type.m_Name == "_"))
                    {
                        auto out = ResolveLocalType(m_Program, m_Unit, m_Scopes, w.m_Type, w.m_Span);
                        return Aborted() ? std::nullopt : std::optional<Type>{std::move(out)};
                    }
                }
            }
        }
        else if (f)
        {
            // R9 step 4: an async fn call is its operation (`block_on(run())`).
            auto out = f->m_AsyncFunction ? EnsureAsyncOperation(m_Program, m_Unit, m_S, *f) : f->m_Result;
            return Aborted() ? std::nullopt : std::optional<Type>{std::move(out)};
        }
    }
    if (e->m_Kind == Expr::Kind::MethodCall)
    {
        auto type = Hint(e->m_Args[0]);
        if (!Aborted() && type)
        {
            return MethodCallHint(*type, e->m_Text, e->m_TypeArgs.get(), e->m_Span);
        }
        return {};
    }
    if (e->m_Kind == Expr::Kind::Cast)
    {
        auto out = ResolveLocalType(m_Program, m_Unit, m_Scopes, e->m_CastType, e->m_Span);
        return Aborted() ? std::nullopt : std::optional<Type>{std::move(out)};
    }
    if (e->m_Kind == Expr::Kind::Initializer && !e->m_Text.empty())
    {
        // A generic literal's hint carries its args (`Holder<u8> { .. }` as a generic
        // call's argument); a bare template literal has no hint of its own.
        Module* owner = nullptr;
        if (!e->m_TypeArgs && (FindTemplate(m_Program, m_Unit, e->m_Text, &owner).first ||
                               FindGenericAlias(m_Program, m_Unit, e->m_Text, &owner)))
        {
            return {};
        }
        auto out = LiteralType(*e, std::nullopt);
        return Aborted() ? std::nullopt : std::optional<Type>{std::move(out)};
    }
    if (e->m_Kind == Expr::Kind::Member)
    {
        if (auto base = Hint(e->m_Args[0]); !Aborted() && base)
        {
            return MemberFieldHint(*base, e->m_Text, e->m_Span);
        }
        if (Aborted())
        {
            return {};
        }
    }
    if (e->m_Kind == Expr::Kind::ArrayLiteral && m_Module.m_LanguageMode == LanguageMode::Beta2026 &&
        !e->m_Args.empty())
    {
        std::optional<Type> elemType;
        for (const auto& item : e->m_Args)
        {
            if (!item || IsDeferrableInferenceExpr(*item))
            {
                continue;
            }
            std::optional<Type> h;
            {
                const PeerHintScope k_Scope(m_InferHint);
                h = Hint(item);
            }
            if (Aborted())
            {
                return {};
            }
            if (h)
            {
                elemType = std::move(h);
                break;
            }
        }
        if (elemType)
        {
            return Type::Array(*elemType, e->m_Args.size());
        }
        return {};
    }
    if (e->m_Kind == Expr::Kind::Length)
    {
        return Type{"usize"};
    }
    if (e->m_Kind == Expr::Kind::RawAddress)
    {
        auto place = Hint(e->m_Args[0]);
        if (Aborted())
        {
            return {};
        }
        return place ? std::optional<Type>{Type::Compose(
                           e->m_Text == "&raw mut" ? Type::Form::Pointer : Type::Form::ConstPointer, *place)}
                     : std::nullopt;
    }
    if (e->m_Kind == Expr::Kind::Subslice || e->m_Kind == Expr::Kind::PointerMethod)
    {
        return e->m_Type;
    }
    if (e->m_Kind == Expr::Kind::Index)
    {
        const auto k_Written = Hint(e->m_Args[0]);
        if (Aborted())
        {
            return {};
        }
        auto base = k_Written;
        while (base && (base->Reference() || base->m_Form == Type::Form::Owner))
        {
            base = *base->m_Element;
        }
        if (e->m_RangeIndex)
        { // L1: `xs[a..b]` is a view (`&mut` only from a `&mut` base)
            if (base && base->StringView())
            {
                return base; // slice 4: text slices are text
            }
            return base && base->m_Form == Type::Form::Array
                       ? std::optional<Type>{Type::Compose(k_Written->m_Form == Type::Form::MutableReference
                                                               ? Type::Form::MutableReference
                                                               : Type::Form::SharedReference,
                                                           Type::Array(*base->m_Element, Type::k_Unsized))}
                       : std::nullopt;
        }
        if (base && base->m_Form == Type::Form::Named && UserOperand(*base) && !DistinctStructure(m_Program, *base))
        {
            // c7 slice 4: `a[i]` on a user type is its ops::Index Output.
            // A generic owner's index (`ArrayList<T>.index`) binds T from the receiver.
            if (const Function* read = IndexMethod(*base, LangItem::Index, "index", e->m_Args[1]))
            {
                if (Aborted())
                {
                    return {};
                }
                if (auto output = MethodHint(read, base); !Aborted() && output && output->m_Element)
                {
                    return *output->m_Element;
                }
            }
            return {};
        }
        return base && (base->m_Form == Type::Form::Array || base->Simd()) ? std::optional<Type>{*base->m_Element}
                                                                           : std::optional<Type>{};
    }
    if (e->m_Kind == Expr::Kind::Unary)
    {
        if (e->m_Text == "!")
        {
            return Type{"bool"};
        }
        const auto k_Operand = Hint(e->m_Args[0]);
        if (Aborted())
        {
            return {};
        }
        if (const auto k_Output = OperatorHint(e->m_Text, k_Operand, std::nullopt, nullptr))
        {
            return Aborted() ? std::nullopt : k_Output;
        }
        return Aborted() ? std::nullopt : k_Operand;
    }
    if (e->m_Kind == Expr::Kind::Binary)
    {
        const auto k_Op = e->m_Text;
        if (k_Op == "??")
        {
            auto left = Hint(e->m_Args[0]);
            if (Aborted())
            {
                return {};
            }
            return left && left->m_Form == Type::Form::Optional ? std::optional<Type>{*left->m_Element}
                                                                : Hint(e->m_Args[1]);
        }
        if (k_Op == "==" || k_Op == "!=" || k_Op == "<" || k_Op == "<=" || k_Op == ">" || k_Op == ">=" ||
            k_Op == "&&" || k_Op == "||")
        {
            return Type{"bool"};
        }
        auto a = Hint(e->m_Args[0]);
        if (Aborted())
        {
            return {};
        }
        auto b = Hint(e->m_Args[1]);
        if (Aborted())
        {
            return {};
        }
        if (const auto k_Output = OperatorHint(k_Op, a, b, &e->m_Args[1]))
        {
            return Aborted() ? std::nullopt : k_Output;
        }
        if (Aborted())
        {
            return {};
        }
        if (a && b && (Widens(*a, *b) || Widens(*b, *a)))
        {
            return Widens(*a, *b) ? b : a; // D935: the operand the other widens into
        }
        if (b && b->Simd() && !(a && a->Simd()))
        {
            return b; // H7.7f: `s * v` is a Simd
        }
        return a ? a : b;
    }
    if (e->m_Kind == Expr::Kind::Match)
    {
        std::optional<Type> joined;
        bool sawNull = false;
        for (const auto& arm : e->m_Arms)
        {
            if (!arm || arm->m_Terminates || !arm->m_Expr)
            {
                continue;
            }
            if (!arm->m_Bindings.empty() || arm->m_Pattern || !arm->m_PayloadPatterns.empty())
            {
                continue;
            }
            if (arm->m_Body && arm->m_Body->m_Kind == Stmt::Kind::Block &&
                std::ranges::any_of(arm->m_Body->m_Statements,
                                    [](const auto& st)
                                    {
                                        return st && st->m_Kind == Stmt::Kind::Binding;
                                    }))
            {
                continue;
            }
            if (arm->m_Expr->m_Kind == Expr::Kind::Null)
            {
                sawNull = true;
                continue;
            }
            if (IsDeferrableInferenceExpr(*arm->m_Expr))
            {
                continue;
            }
            auto h = Hint(arm->m_Expr);
            if (Aborted())
            {
                return {};
            }
            if (!h || h->m_Name == "void" || h->m_Name == "never")
            {
                continue;
            }
            if (!joined || (h->m_Form == Type::Form::Optional && h->m_Element && *h->m_Element == *joined) ||
                Widens(*joined, *h))
            {
                joined = std::move(h);
            }
            else if (*joined != *h &&
                     !(joined->m_Form == Type::Form::Optional && joined->m_Element && *joined->m_Element == *h) &&
                     !Widens(*h, *joined))
            {
                return {};
            }
        }
        if (joined && sawNull && joined->m_Form != Type::Form::Optional)
        {
            return Type::Compose(Type::Form::Optional, *joined);
        }
        return joined;
    }
    return {};
}
// c7 slice 5 (D738): the hint of an operator on a user type is its std::ops method's result
// (the conformance's Output, `v * 2.0` with `Mul<f32>.Output = W` -> W), not the left type.
// The same choice as operator_call (left type's conformances, right operand picks among
// several), without its diagnostics: no / several fits -> no hint. A scalar left with a
// user right (`k * v`) takes the statement method's result.
auto Checker::OperatorHint(std::string_view op, std::optional<Type> left, std::optional<Type> right, const E* rhs)
    -> std::optional<Type>
{
    const auto k_Strip = [](std::optional<Type>& t)
    {
        while (t && t->Reference())
        {
            t = *t->m_Element;
        }
    };
    k_Strip(left);
    k_Strip(right);
    const auto k_Entry = OperatorInterfaceMethod(op, rhs == nullptr, false);
    if (!k_Entry || !left || DistinctStructure(m_Program, *left))
    {
        return {};
    }
    const auto [k_Role, k_Method] = *k_Entry;
    const Interface* interface = m_Program.LangInterface(k_Role);
    if (rhs && right && UserOperand(*right) && !DistinctStructure(m_Program, *right) &&
        left->m_Form == Type::Form::Named && (left->Numeric() || left->m_Name == "bool"))
    {
        auto found = StatementOperatorMethods(*left, interface, k_Method, *rhs, (*rhs)->m_Span);
        if (Aborted())
        {
            return {};
        }
        return found.size() == 1 ? std::optional<Type>{found[0]->m_Result} : std::nullopt;
    }
    if (!interface || !UserOperand(*left))
    {
        return {};
    }
    const auto k_Key = ConformanceKey(m_Program, *left);
    std::vector<Function*> candidates;
    for (auto it = m_Program.m_ConformanceMethods.lower_bound({interface, k_Key, "", ""});
         it != m_Program.m_ConformanceMethods.end() && std::get<0>(it->first) == interface &&
         std::get<1>(it->first) == k_Key;
         ++it)
    {
        if (std::get<3>(it->first) == k_Method)
        {
            candidates.push_back(it->second.first);
        }
    }
    if (candidates.size() > 1 && rhs)
    {
        const bool k_Floating = IsFloatingLiteral(*rhs);
        const bool k_Integral =
            !k_Floating && (*rhs)->m_Kind == Expr::Kind::Integer && (*rhs)->m_Literal == Expr::Literal::Number;
        std::erase_if(
            candidates,
            [&](Function* f)
            {
                const Type& param = f->m_Parameters[1].m_Type;
                const Type& want = param.Reference() ? *param.m_Element : param;
                return !(right ? *right == want : k_Floating ? want.Floating() : k_Integral ? want.Integer() : false);
            });
    }
    return candidates.size() == 1 ? std::optional<Type>{candidates[0]->m_Result} : std::nullopt;
}
auto Checker::Fold(const std::string& op, Wide a, Wide b, Type t, Span span) -> Wide
{
    Wide v = 0;
    const Wide k_Low = Minimum(t);
    const Wide k_High = Maximum(t);
    const auto k_Invalid = [&]() -> Wide
    {
        FailNonthrowing(m_S, "E0501", "invalid constant arithmetic: '" + op + "' for " + t.m_Name, span);
        return Wide{0};
    };
    using Bits = unsigned _BitInt(256);
    const auto k_BitWidth = static_cast<unsigned>(t.Bits());
    if (op == "+%" || op == "-%" || op == "*%")
    {
        // D49: modulo 2^bits, then reinterpreted as signed; never E0501. Unsigned 256-bit
        // host arithmetic wraps mod 2^256, which 2^bits divides, so the low bits are exact.
        const Bits k_X = static_cast<Bits>(a);
        const Bits k_Y = static_cast<Bits>(b);
        const Bits k_R = (op == "+%" ? k_X + k_Y : op == "-%" ? k_X - k_Y : k_X * k_Y) & ((Bits{1} << k_BitWidth) - 1U);
        return t.SignedInt() && k_R > static_cast<Bits>(k_High)
                   ? static_cast<Wide>(k_R) - static_cast<Wide>(Bits{1} << k_BitWidth)
                   : static_cast<Wide>(k_R);
    }
    if (op == "+")
    {
        v = a + b;
    }
    else if (op == "-")
    {
        v = a - b;
    }
    else if (op == "*")
    {
        // Bound magnitudes before multiplication (invalid() does not return): a product that
        // passes is within the type's range, so the 256-bit host Wide never overflows (D44).
        const Wide k_Aa = a < 0 ? -a : a;
        const Wide k_Bb = b < 0 ? -b : b;
        const Wide k_Limit = (a < 0) != (b < 0) ? -k_Low : k_High;
        if (k_Bb && k_Aa > k_Limit / k_Bb)
        {
            return k_Invalid();
        }
        v = a * b;
    }
    else if (op == "/" || op == "%")
    {
        if (b == 0 || (a == k_Low && b == -1 && t.SignedInt()))
        {
            return k_Invalid();
        }
        v = op == "/" ? a / b : a % b;
    }
    else if (op == "<<" || op == ">>")
    {
        if (b < 0 || b >= t.Bits())
        {
            return k_Invalid();
        }
        const Bits k_Mask = (Bits{1} << k_BitWidth) - 1U;
        const auto k_Shift = static_cast<unsigned>(b);
        if (op == "<<")
        {
            v = static_cast<Wide>(((static_cast<Bits>(a) & k_Mask) << k_Shift) & k_Mask);
            if (t.SignedInt() && v > k_High)
            {
                v -= static_cast<Wide>(Bits{1} << k_BitWidth);
            }
        }
        else if (a < 0)
        {
            const Bits k_Fill = k_Shift == 0 ? Bits{0} : (~Bits{0}) << (256U - k_Shift);
            v = static_cast<Wide>((static_cast<Bits>(a) >> k_Shift) | k_Fill);
        }
        else
        {
            v = static_cast<Wide>(static_cast<Bits>(a) >> k_Shift);
        }
    }
    else if (op == "&")
    {
        v = static_cast<Wide>(static_cast<Bits>(a) & static_cast<Bits>(b));
    }
    else if (op == "|")
    {
        v = static_cast<Wide>(static_cast<Bits>(a) | static_cast<Bits>(b));
    }
    else if (op == "^")
    {
        v = static_cast<Wide>(static_cast<Bits>(a) ^ static_cast<Bits>(b));
    }
    else if (op == "==")
    {
        return a == b;
    }
    else if (op == "!=")
    {
        return a != b;
    }
    else if (op == "<")
    {
        return a < b;
    }
    else if (op == "<=")
    {
        return a <= b;
    }
    else if (op == ">")
    {
        return a > b;
    }
    else if (op == ">=")
    {
        return a >= b;
    }
    else if (op == "&&")
    {
        return a && b;
    }
    else if (op == "||")
    {
        return a || b;
    }
    if (v < k_Low || v > k_High)
    {
        return k_Invalid();
    }
    return v;
}

} // namespace Agni
