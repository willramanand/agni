#include "sema/CheckerInternal.hpp"

#include <algorithm>
#include <cstddef>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

namespace Agni
{

auto Checker::ParameterIndex(const Function& f, const Type& t) -> std::optional<size_t>
{
    return GenericParameterIndex(f, t);
}
auto Checker::LengthMentionsUnbound(const Function& f, const Expr& e, const Bindings& bound) -> bool
{
    if (e.m_Kind == Expr::Kind::Name)
    {
        auto index = ParameterIndex(f, Type{e.m_Text});
        return index && !bound[*index];
    }
    if (e.m_Kind == Expr::Kind::Unary)
    {
        return LengthMentionsUnbound(f, *e.m_Args[0], bound);
    }
    if (e.m_Kind == Expr::Kind::Binary)
    {
        return LengthMentionsUnbound(f, *e.m_Args[0], bound) || LengthMentionsUnbound(f, *e.m_Args[1], bound);
    }
    return false;
}
auto Checker::MentionsUnbound(const Function& f, const Type& t, const Bindings& bound) const -> bool
{
    if (t.m_Form == Type::Form::Parameter)
    {
        auto index = ParameterIndex(f, t);
        return index && !bound[*index];
    }
    if (t.m_Traits && t.m_Traits->m_Parametric)
    {
        auto [_, args] = InstanceParts(t);
        return args && std::any_of(args->begin(), args->end(),
                                   [&](const Type& arg)
                                   {
                                       return MentionsUnbound(f, arg, bound);
                                   });
    }
    if (t.m_Form == Type::Form::Array && t.m_LengthExpr && LengthMentionsUnbound(f, *t.m_LengthExpr, bound))
    {
        return true;
    }
    return (t.m_Element && MentionsUnbound(f, *t.m_Element, bound)) ||
           (t.m_Error && MentionsUnbound(f, *t.m_Error, bound));
}
// R4c c5: an instance's template and arguments (null for any other type).
auto Checker::InstanceParts(const Type& t) const -> std::pair<const void*, const std::vector<Type>*>
{
    if (t.m_Form != Type::Form::Named || !t.m_Traits)
    {
        return {};
    }
    static const int k_TupleSentinel = 0;
    if (const auto k_Found = m_Program.m_Structures->find(t.m_Name); k_Found != m_Program.m_Structures->end())
    {
        if (k_Found->second->m_Tuple)
        {
            return {&k_TupleSentinel, &k_Found->second->m_InstanceArgs};
        }
        if (k_Found->second->m_InstanceOf)
        {
            return {k_Found->second->m_InstanceOf, &k_Found->second->m_InstanceArgs};
        }
    }
    if (const auto k_E = m_Program.m_Enumerations->find(t.m_Name);
        k_E != m_Program.m_Enumerations->end() && k_E->second->m_InstanceOf)
    {
        return {k_E->second->m_InstanceOf, &k_E->second->m_InstanceArgs};
    }
    return {};
}
// Returns `T` when `t` is an instantiated `std::collection::array_list::ArrayList<T>`.
auto Checker::ArrayListElement(const Type& t) const -> const Type*
{
    if (t.m_Form != Type::Form::Named || !m_Program.m_Structures)
    {
        return nullptr;
    }
    const auto k_It = m_Program.m_Structures->find(t.m_Name);
    if (k_It == m_Program.m_Structures->end())
    {
        return nullptr;
    }
    const Structure* st = k_It->second;
    const Structure* root = st->m_InstanceOf ? st->m_InstanceOf : st;
    if (root->m_ModuleName == "std.collection.array_list" && root->m_Name == "ArrayList" &&
        st->m_InstanceArgs.size() == 1)
    {
        return &st->m_InstanceArgs[0];
    }
    return nullptr;
}
// Binds the unbound parameters `pattern` mentions from `actual`; false on a shape clash or
// a conflicting earlier binding. `&T` also matches `&mut X` (the call reborrows).
auto Checker::Unify(const Function& f, const Type& pattern, const Type& actual, Bindings& bound) -> bool
{
    if (pattern.m_Form == Type::Form::Parameter)
    {
        auto index = ParameterIndex(f, pattern);
        if (!index)
        {
            return pattern == actual;
        }
        if (ProjectionParts(pattern))
        {
            // `T.Name` binds nothing; the substituted parameter type checks the argument.
            return true;
        }
        const size_t k_Idx = *index;
        auto& slot = bound[k_Idx];
        if (!slot)
        {
            slot = actual;
            return true;
        }
        return *slot == actual || MatchDefaultSelfTypes(*slot, actual);
    }
    if (!NeedsSubstitution(pattern))
    {
        return true; // checked against the argument by the ordinary rules
    }
    if (pattern.m_Form == Type::Form::Named)
    {
        // `Pair<T, u8>` against `Pair<i32, u8>`: same template, arguments unify.
        auto [want, wantArgs] = InstanceParts(pattern);
        auto [have, haveArgs] = InstanceParts(actual);
        if (!want || want != have || wantArgs->size() != haveArgs->size())
        {
            return false;
        }
        for (size_t i = 0; i < wantArgs->size(); ++i)
        {
            if (!Unify(f, (*wantArgs)[i], (*haveArgs)[i], bound))
            {
                return false;
            }
        }
        return true;
    }
    const bool k_Reborrow =
        pattern.m_Form == Type::Form::SharedReference && actual.m_Form == Type::Form::MutableReference;
    if (pattern.m_Form != actual.m_Form && !k_Reborrow)
    {
        return false;
    }
    // L1444: `&T[N]` / `&mut T[N]` and `&ArrayList<T>` / `&mut ArrayList<T>` coerce to a
    // `Slice<T>` / `SliceMut<T>` view, binding the view's element parameter.
    if (pattern.Reference() && pattern.m_Element && pattern.m_Element->m_Form == Type::Form::Array &&
        pattern.m_Element->m_Length == Type::k_Unsized && actual.m_Element && pattern.m_Element->m_Element)
    {
        if (actual.m_Element->m_Form == Type::Form::Array && actual.m_Element->m_Element)
        {
            return Unify(f, *pattern.m_Element->m_Element, *actual.m_Element->m_Element, bound);
        }
        if (const Type* elem = ArrayListElement(*actual.m_Element))
        {
            return Unify(f, *pattern.m_Element->m_Element, *elem, bound);
        }
    }
    if (pattern.m_Form == Type::Form::Array)
    {
        if (pattern.m_Length == Type::k_Unsized || actual.m_Length == Type::k_Unsized)
        {
            if (pattern.m_Length != actual.m_Length)
            {
                return false;
            }
        }
        else if (!pattern.m_LengthExpr)
        {
            if (actual.m_LengthExpr || pattern.m_Length != actual.m_Length)
            {
                return false;
            }
        }
        else if (pattern.m_LengthExpr->m_Kind == Expr::Kind::Name)
        {
            auto index = ParameterIndex(f, Type{pattern.m_LengthExpr->m_Text});
            if (!index)
            {
                if (!actual.m_LengthExpr || pattern.m_LengthText != actual.m_LengthText)
                {
                    return false;
                }
            }
            else if (!actual.m_LengthExpr)
            {
                Type inferred{ConstArgumentText(Wide(actual.m_Length))};
                const size_t k_Idx = *index;
                auto& slot = bound[k_Idx];
                if (!slot)
                {
                    slot = std::move(inferred);
                }
                else if (*slot != inferred)
                {
                    return false;
                }
            }
            else if (actual.m_LengthExpr->m_Kind == Expr::Kind::Name)
            {
                const auto* p = ConstParameter(m_Program, actual.m_LengthExpr->m_Text);
                Type inferred = p ? p->m_Type : Type{actual.m_LengthExpr->m_Text};
                inferred.m_Form = Type::Form::Parameter;
                const size_t k_Idx = *index;
                auto& slot = bound[k_Idx];
                if (!slot)
                {
                    slot = std::move(inferred);
                }
                else if (*slot != inferred)
                {
                    return false;
                }
            }
            else
            {
                const Type k_Substituted = Substitute(f, pattern, bound);
                if (Aborted() || !k_Substituted.m_LengthExpr || k_Substituted.m_LengthText != actual.m_LengthText)
                {
                    return false;
                }
            }
        }
        else
        {
            const Type k_Substituted = Substitute(f, pattern, bound);
            if (Aborted())
            {
                return false;
            }
            if (k_Substituted.m_LengthExpr)
            {
                if (!actual.m_LengthExpr || k_Substituted.m_LengthText != actual.m_LengthText)
                {
                    return false;
                }
            }
            else if (actual.m_LengthExpr || k_Substituted.m_Length != actual.m_Length)
            {
                return false;
            }
        }
    }
    if (pattern.SignatureLeaf())
    { // RF2.d.2 (F-035): parameters unify pairwise
        if (!actual.SignatureLeaf() || pattern.m_Params->size() != actual.m_Params->size())
        {
            return false;
        }
        for (size_t i = 0; i < pattern.m_Params->size(); ++i)
        {
            if (!Unify(f, (*pattern.m_Params)[i], (*actual.m_Params)[i], bound))
            {
                return false;
            }
        }
    }
    if (pattern.m_Element && (!actual.m_Element || !Unify(f, *pattern.m_Element, *actual.m_Element, bound)))
    {
        return false;
    }
    return !pattern.m_Error || (actual.m_Error && Unify(f, *pattern.m_Error, *actual.m_Error, bound));
}
// A `fn(A): R` bound signature with the call's inferred args substituted.
auto Checker::SubstituteSignature(const Function& f, const Type& sig, const Bindings& bound) -> Type
{
    std::vector<Type> params;
    for (const auto& p : *sig.m_Params)
    {
        Type sub = Substitute(f, p, bound);
        if (Aborted())
        {
            return {};
        }
        params.push_back(std::move(sub));
    }
    Type out = Substitute(f, *sig.m_Element, bound);
    if (Aborted())
    {
        return {};
    }
    return Type::FunctionPointer(std::move(params), std::move(out), false);
}
// R4d d3 slice 2 (D747): `argument` meets `F: Fn(sig)` / `FnMut(sig)` when it is a closure
// type of that signature (an FnMut closure only for FnMut), a plain `fn(sig)` pointer, or an
// enclosing generic fn's own Fn-bounded parameter of the same signature.
auto Checker::MeetsFnBound(const GenericParam& p, const Type& sig, const Type& argument) -> bool
{
    return SatisfiesFnBound(m_Program, p, sig, argument,
                            argument.m_Form == Type::Form::Parameter ? FnBounded(argument) : nullptr);
}
// SA.9 (spec 11): the call-interface conformance of a concrete type. A closure type conforms
// to `Fn` / `FnMut` / `FnOnce` by its body (D752); a native `fn(A): R` pointer conforms to
// `Fn(A): R` (so to FnMut and FnOnce too): no conversion rule, the pointer is one more
// conforming type. An `extern C fn(..)` pointer does not conform.
auto Checker::ResolveFnConformance(const Type& argument) const -> std::optional<Agni::FnConformance>
{
    return ClosureFnConformance(m_Program, argument);
}
// The native `fn(..)` signature a conforming closure type or fn pointer carries (D861).
auto Checker::FnArgumentSignature(const Type& argument) const -> std::optional<Type>
{
    if (auto conforms = ResolveFnConformance(argument))
    {
        return std::move(conforms->m_Signature);
    }
    return std::nullopt;
}
// The enclosing generic fn's Fn-bounded parameter `t` names, else nullptr.
auto Checker::FnBounded(const Type& t) const -> const GenericParam*
{
    if (t.m_Form != Type::Form::Parameter || !m_CurrentFunction)
    {
        return nullptr;
    }
    for (const auto& p : m_CurrentFunction->m_Generics)
    {
        if (p.m_Name == t.m_Name && p.m_FnSignature)
        {
            return &p;
        }
    }
    return nullptr;
}
auto Checker::Substitute(const Function& f, const Type& t, const Bindings& bound) -> Type
{
    return SubstituteGeneric(m_Program, f, t, bound);
}
auto Checker::CallableArgumentSpan(const Expr& call, const Function& f, const GenericParam& p) -> std::optional<Span>
{
    std::optional<Span> use;
    for (size_t j = 0; j < f.m_Parameters.size() && j < call.m_Args.size(); ++j)
    {
        const auto& param = f.m_Parameters[j].m_Type;
        const auto& type = param.Reference() ? *param.m_Element : param;
        if (type.m_Form == Type::Form::Parameter && type.m_Name == p.m_Name)
        {
            if (use)
            {
                return std::nullopt; // Two arguments share the same callable parameter.
            }
            use = call.m_Args[j]->m_Span;
        }
    }
    return use;
}
auto Checker::SubstituteCallResult(const Expr& call, const Function& f, const Bindings& bound) -> Type
{
    const auto k_VoidSlots = std::ranges::count_if(bound,
                                                   [](const auto& t)
                                                   {
                                                       return t && t->m_Name == "void";
                                                   });
    if (k_VoidSlots == 0)
    {
        return Substitute(f, f.m_Result, bound);
    }
    std::vector<VoidCallback> callbacks;
    for (const auto& p : f.m_Generics)
    {
        if (!p.m_FnSignature || p.m_FnSignature->m_Element->m_Form != Type::Form::Parameter)
        {
            continue;
        }
        const auto k_I = ParameterIndex(f, *p.m_FnSignature->m_Element);
        if (k_I)
        {
            const auto& slot = bound[*k_I];
            if (slot && slot->m_Name == "void")
            {
                const auto k_Use = CallableArgumentSpan(call, f, p);
                callbacks.push_back({*k_I, k_Use.value_or(call.m_Span), k_Use ? &p : nullptr});
            }
        }
    }
    const auto* owner = callbacks.empty() ? nullptr : FindDeclarationOwner(m_Program, f);
    // A failure inside result substitution has no slot identity. Only
    // name a callback when it is the sole possible source of void.
    const auto* callback = callbacks.size() == 1 && k_VoidSlots == 1 ? &callbacks.front() : nullptr;
    const VoidResultUse k_Context(m_Program, m_S, callback ? callback->m_Use : call.m_Span,
                                  callback ? callback->m_Bound : nullptr, owner ? owner->m_Source : nullptr);
    auto made = Substitute(f, f.m_Result, bound);
    if (Aborted())
    {
        return {};
    }
    if (!m_Program.m_Navigating && !f.m_Builtin)
    {
        m_VoidCalls.push_back({call.m_InstanceCall, call.m_Span, std::move(callbacks), k_Context.m_Declaration});
    }
    return made;
}
auto Checker::Satisfies(const Type& type, const Interface* interface) -> bool
{
    return SatisfiesInterface(m_Program, type, interface);
}
auto Checker::GenericCall(E& e, const Function& f, const std::optional<Type>& expected, bool instance) -> Type
{
    const bool k_Operands = std::exchange(m_GenericOperator, false); // nested calls: plain
    Bindings bound(f.m_Generics.size());
    if (e->m_TypeArgs)
    {
        const auto& written = *e->m_TypeArgs;
        // D476: args written on the type (`Pair<u8>.make()`) bind the template's params;
        // args on the method (`p.m<T>()`) bind the method's own.
        // L7.3: synthetic `$Fn*` bounds from bare `f: FnMut(..)` params are always inferred.
        const size_t k_First = e->m_TypeArgsOnType ? 0 : f.m_OwnerGenerics;
        const size_t k_AllWant = e->m_TypeArgsOnType ? f.m_OwnerGenerics : (f.m_Generics.size() - f.m_OwnerGenerics);
        size_t want = 0;
        if (e->m_TypeArgsOnType)
        {
            want = f.m_OwnerGenerics;
        }
        else
        {
            for (size_t gi = f.m_OwnerGenerics; gi < f.m_Generics.size(); ++gi)
            {
                if (!f.m_Generics[gi].m_Name.starts_with("$Fn"))
                {
                    ++want;
                }
            }
        }
        const bool k_BindAll = written.size() == k_AllWant;
        if (!k_BindAll && written.size() != want)
        {
            // D459: D115 names an E04xx code, not indexed yet; E0102 until it lands.
            FailNonthrowing(m_S, "E0102",
                            "'" + e->m_Text + "' takes " + std::to_string(want) + " type argument" +
                                (want == 1 ? "" : "s") + (e->m_TypeArgsOnType ? " on its type" : "") + ", got " +
                                std::to_string(written.size()),
                            GenericNameSpan(m_S, *e));
            return {};
        }
        size_t wi = 0;
        for (size_t slot = k_First; wi < written.size() && slot < f.m_Generics.size(); ++slot)
        {
            const auto& param = f.m_Generics[slot];
            if (!k_BindAll && param.m_Name.starts_with("$Fn"))
            {
                continue;
            }
            if (param.m_ConstType)
            {
                if (written[wi].m_Resolved)
                {
                    bound[slot] = written[wi].m_Type;
                }
                else
                {
                    const LocalNames k_Locals = LocalBindingNames(m_Scopes);
                    bound[slot] = ConstTypeArgument(m_Program, m_Unit, param, e->m_Text, written[wi], &k_Locals);
                    if (Aborted())
                    {
                        return {};
                    }
                }
                ++wi;
                continue;
            }
            if (written[wi].m_Value)
            {
                FailNonthrowing(m_S, "E0102",
                                "type parameter '" + param.m_Name + "' of '" + e->m_Text +
                                    "' takes a type, not a constant",
                                written[wi].m_Span);
                return {};
            }
            const bool k_UninitArg =
                e->m_TypeArgsOnType &&
                ((f.m_MethodType && f.m_MethodType->m_Traits && f.m_MethodType->m_Traits->m_NeverDrops) ||
                 (f.m_Result.m_Traits && f.m_Result.m_Traits->m_NeverDrops));
            const UninitLinearArrayScope k_UninitScope(k_UninitArg);
            bound[slot] = written[wi].m_Resolved
                              ? written[wi].m_Type
                              : ResolveLocalType(m_Program, m_Unit, m_Scopes, written[wi].m_Type, written[wi].m_Span);
            if (Aborted())
            {
                return {};
            }
            ++wi;
        }
    }
    if (instance && f.m_OwnerGenerics && !e->m_Args.empty())
    {
        // D476: the receiver's instance binds the template's params (`p.m()` on a
        // `Pair<u8, u64>`), seen through references / owners on both sides.
        Type pattern = f.m_Parameters[0].m_Type;
        Type told = e->m_Args[0]->m_Type;
        while (pattern.Reference() || pattern.m_Form == Type::Form::Owner)
        {
            pattern = *pattern.m_Element;
        }
        while (told.Reference() || told.m_Form == Type::Form::Owner)
        {
            told = *told.m_Element;
        }
        if (f.m_SealedBuiltin && told.m_Form == Type::Form::Array)
        {
            told = Type::Array(*told.m_Element, Type::k_Unsized); // R5c.1: arrays auto-view
        }
        if (!Unify(f, pattern, told, bound))
        {
            if (Aborted())
            {
                return {};
            }
            FailNonthrowing(m_S, "E0102",
                            "receiver of '" + e->m_Text + "' is " + DisplayType(e->m_Args[0]->m_Type) +
                                ", which does not fit " + DisplayType(f.m_Parameters[0].m_Type),
                            e->m_Args[0]->m_Span);
            return {};
        }
        if (Aborted())
        {
            return {};
        }
    }
    if (expected && MentionsUnbound(f, f.m_Result, bound))
    {
        // A clash is not an error here: the ordinary result check reports it.
        Bindings trial = bound;
        if (Unify(f, f.m_Result, *expected, trial))
        {
            bound = std::move(trial);
        }
        if (Aborted())
        {
            return {};
        }
    }
    std::vector<bool> checked(e->m_Args.size(), false);
    // A bare generic call argument (`make()`) cannot tell its own parameters alone; it waits
    // for the other arguments, then takes the substituted parameter type as its expected one.
    const auto k_BareGenericCall = [&](const E& arg)
    {
        if (arg->m_Kind != Expr::Kind::Call || arg->m_TypeArgs || arg->m_Text.find_last_of('.') != std::string::npos)
        {
            return false;
        }
        const auto* g = FindFunction(arg->m_Text, arg->m_Span);
        return g && !g->m_Generics.empty() && NeedsSubstitution(g->m_Result);
    };
    const auto k_InferFrom = [&](size_t i, bool deferrable)
    {
        const Type& pattern = f.m_Parameters[i].m_Type;
        // A method's receiver never mentions the method's own parameters (D468); it is
        // checked as a receiver below.
        if ((instance && i == 0) || !MentionsUnbound(f, pattern, bound))
        {
            return false;
        }
        // A name, borrow or typed literal tells its type without being checked; anything
        // else (an integer literal, an expression) is checked on its own first.
        Bindings trial = bound;
        struct HintScope
        {
            bool& m_Flag;
            bool m_Outer;
            explicit HintScope(bool& f) : m_Flag(f), m_Outer(f)
            {
                m_Flag = true;
            }
            ~HintScope()
            {
                m_Flag = m_Outer;
            }
        };
        std::optional<Type> told;
        {
            const HintScope k_Scope(m_InferHint);
            told = Hint(e->m_Args[i]);
        }
        if (Aborted())
        {
            return false;
        }
        if (told && Unify(f, pattern, *told, trial))
        {
            bound = std::move(trial);
        }
        if (Aborted())
        {
            return false;
        }
        if (!MentionsUnbound(f, pattern, bound))
        {
            return false;
        }
        if (deferrable && k_BareGenericCall(e->m_Args[i]))
        {
            return true;
        }
        if (Aborted())
        {
            return false;
        }
        // L7.3: an immediate callable parameter (generic `F: Fn..`, `fn(A): R`, `&Fn(A): R`,
        // `own Fn(A): R`) supplies parameter types (and concrete output if bound) to a
        // closure literal. Defer when parameter types or an inferred output are not bound yet.
        std::optional<Type> closureExpected;
        std::optional<Type> callbackResult;
        const auto& arg = *e->m_Args[i];
        const bool k_Borrowed = pattern.Reference() && arg.m_Kind == Expr::Kind::Borrow;
        const auto& value = k_Borrowed ? *arg.m_Args[0] : arg;
        const auto& parameter = k_Borrowed ? *pattern.m_Element : pattern;
        const auto k_ClosureLit = [&](const Expr& v) -> Function*
        {
            const Expr* target = &v;
            if (target->m_Kind == Expr::Kind::New && target->m_Args.size() == 1 && target->m_Args[0])
            {
                target = target->m_Args[0].Get();
            }
            if (target->m_Kind == Expr::Kind::Name && target->m_Text.starts_with("$closure"))
            {
                const auto k_It = m_Functions.find(target->m_Text);
                return k_It != m_Functions.end() && k_It->second->m_Closure ? k_It->second : nullptr;
            }
            return nullptr;
        };
        if (const Function* cl = k_ClosureLit(value))
        {
            const Type* boundSig = nullptr;
            std::string ifaceKind = "Fn";
            if (parameter.m_Form == Type::Form::Parameter)
            {
                const auto k_Index = ParameterIndex(f, parameter);
                if (k_Index && f.m_Generics[*k_Index].m_FnSignature)
                {
                    boundSig = &*f.m_Generics[*k_Index].m_FnSignature;
                    ifaceKind = f.m_Generics[*k_Index].m_FnBoundOnce      ? "FnOnce"
                                : f.m_Generics[*k_Index].m_FnBoundMutable ? "FnMut"
                                                                          : "Fn";
                }
            }
            else if (parameter.FnPointer() || parameter.FnInterface())
            {
                boundSig = &parameter;
            }
            else if ((parameter.Reference() || parameter.m_Form == Type::Form::Owner) && parameter.m_Element &&
                     parameter.m_Element->FnInterface())
            {
                boundSig = parameter.m_Element.get();
                ifaceKind = parameter.m_Element->m_Name.Str();
            }
            if (boundSig && boundSig->m_Params)
            {
                const bool k_ParamsUnbound = std::ranges::any_of(*boundSig->m_Params,
                                                                 [&](const Type& pt)
                                                                 {
                                                                     return MentionsUnbound(f, pt, bound);
                                                                 });
                const bool k_OutputUnbound = boundSig->m_Element && MentionsUnbound(f, *boundSig->m_Element, bound);
                const bool k_OmitsResult = cl->m_InferClosureResult ||
                                           (cl->m_Result.m_Form == Type::Form::Named && cl->m_Result.m_Name.Empty());
                if (deferrable && (k_ParamsUnbound || (k_OmitsResult && k_OutputUnbound)))
                {
                    return true;
                }
                std::vector<Type> resolvedParams;
                bool anyParamBound = false;
                for (const auto& sp : *boundSig->m_Params)
                {
                    if (!MentionsUnbound(f, sp, bound))
                    {
                        Type sub = Substitute(f, sp, bound);
                        if (Aborted())
                        {
                            return false;
                        }
                        resolvedParams.push_back(std::move(sub));
                        anyParamBound = true;
                    }
                    else
                    {
                        resolvedParams.emplace_back("");
                    }
                }
                std::optional<Type> resolvedOut;
                if (boundSig->m_Element && !k_OutputUnbound)
                {
                    Type out = Substitute(f, *boundSig->m_Element, bound);
                    if (Aborted())
                    {
                        return false;
                    }
                    resolvedOut = std::move(out);
                    callbackResult = *resolvedOut;
                }
                if (anyParamBound || resolvedOut || boundSig->m_Params->empty())
                {
                    Type sigIface =
                        Type::FnInterfaceType(ifaceKind, std::move(resolvedParams), resolvedOut.value_or(Type{""}));
                    callbackResult = std::move(sigIface);
                    if (!k_OutputUnbound && (parameter.FnPointer() ||
                                             (pattern.m_Form == Type::Form::Owner && pattern.m_Element &&
                                              pattern.m_Element->FnInterface()) ||
                                             (k_Borrowed && pattern.m_Element && pattern.m_Element->FnInterface())))
                    {
                        Type exp = Substitute(f, pattern, bound);
                        if (Aborted())
                        {
                            return false;
                        }
                        closureExpected = std::move(exp);
                    }
                }
            }
        }
        Expression(e->m_Args[i], closureExpected, callbackResult ? ExpectedType(&*callbackResult) : ExpectedType{});
        if (Aborted())
        {
            return false;
        }
        checked[i] = true;
        if (!Unify(f, pattern, e->m_Args[i]->m_Type, bound))
        {
            if (Aborted())
            {
                return false;
            }
            FailNonthrowing(m_S, "E0102",
                            "argument " + std::to_string(i + 1) + " of '" + e->m_Text + "' is " +
                                DisplayType(e->m_Args[i]->m_Type) + ", which does not fit " + DisplayType(pattern),
                            e->m_Args[i]->m_Span);
            return false;
        }
        if (Aborted())
        {
            return false;
        }
        return false;
    };
    std::vector<size_t> deferred;
    for (size_t i = 0; i < e->m_Args.size(); ++i)
    {
        if (k_InferFrom(i, true))
        {
            deferred.push_back(i);
        }
        if (Aborted())
        {
            return {};
        }
    }
    for (const size_t k_I : deferred)
    {
        k_InferFrom(k_I, false);
        if (Aborted())
        {
            return {};
        }
    }
    // R8.1 (D861): `F: FnOnce(): R` bound to a closure or fn pointer tells the parameters
    // its signature mentions (`spawn(fn (): i32 { .. })` binds R = i32).
    for (size_t i = 0; i < f.m_Generics.size(); ++i)
    {
        const auto& p = f.m_Generics[i];
        if (p.m_FnSignature && bound[i] && MentionsUnbound(f, *p.m_FnSignature, bound))
        {
            if (const auto k_Told = FnArgumentSignature(*bound[i]))
            {
                Bindings trial = bound;
                if (Unify(f, *p.m_FnSignature, *k_Told, trial))
                {
                    bound = std::move(trial);
                }
                if (Aborted())
                {
                    return {};
                }
            }
        }
    }
    for (size_t i = 0; i < f.m_Generics.size(); ++i)
    {
        if (!bound[i])
        {
            // D459: D115 names an E04xx code, not indexed yet.
            FailNonthrowing(m_S, "E0102",
                            std::string("cannot infer ") + (f.m_Generics[i].m_ConstType ? "const" : "type") +
                                " parameter '" + f.m_Generics[i].m_Name + "' of '" + e->m_Text +
                                "'; write it explicitly: " + e->m_Text + "<..>(..)",
                            e->m_Span);
            return {};
        }
        const auto& p = f.m_Generics[i];
        const Type& argument = *bound[i];
        if (p.m_ConstType)
        {
            if (IsConstArgument(argument))
            {
                ConstArgRangeCheck(m_S, p, e->m_Text, ConstArgumentValue(argument), e->m_Span);
                if (Aborted())
                {
                    return {};
                }
            }
            else if (const auto* enclosing = ConstParameter(m_Program, argument.m_Name.Str());
                     enclosing && enclosing->m_ConstType->m_Name != p.m_ConstType->m_Name)
            {
                FailNonthrowing(m_S, "E0102",
                                "const parameter '" + p.m_Name + "' of '" + e->m_Text + "' has type " +
                                    p.m_ConstType->m_Name + ", got '" + enclosing->m_Name + "' of type " +
                                    enclosing->m_ConstType->m_Name,
                                e->m_Span);
                return {};
            }
            continue;
        }
        const auto k_Unmet = [&](const std::string& boundName, const char* code, const std::string& hint = {},
                                 const FnConformance* callback = nullptr)
        {
            // E0414 = no declared conformance (D568); `Copy` is no impl, so E0102 (D593).
            std::string message;
            if (!callback || !callback->m_Literal)
            {
                message = "type ";
            }
            message += DisplayType(argument);
            if (callback && callback->m_Literal)
            {
                const auto k_Kind = callback->m_OnceBody ? "FnOnce" : callback->m_MutableBody ? "FnMut" : "Fn";
                message += " with signature ";
                message += k_Kind;
                message += DisplayType(callback->m_Signature).substr(2);
                if (callback->m_Literal->m_BorrowFrom == "self" ||
                    (callback->m_Literal->m_AsyncFunction && !callback->m_Literal->m_ClosureCaptures.empty()))
                {
                    message += " from self";
                }
            }
            message += " does not implement ";
            message += boundName;
            if (p.m_Name.starts_with("$Fn"))
            {
                message += ", required by callable parameter in '";
            }
            else
            {
                message += ", required by the bound of '";
                message += p.m_Name;
                message += "' in '";
            }
            message += e->m_Text;
            message += '\'';
            if (std::string_view(code) == "E0863" || std::string_view(code) == "E0864")
            {
                RejectMarkerBound(m_Program, m_S, e->m_Span, argument, p, FindDeclarationOwner(m_Program, f), boundName,
                                  "call", message, hint + DeclaredBoundHelp(m_Program, f));
                return;
            }
            message += BoundFailureTail(m_Program, boundName, argument);
            message += hint;
            message += DeclaredBoundHelp(m_Program, f);
            if (!callback)
            {
                FailNonthrowing(m_S, code, message, e->m_Span);
                return;
            }
            // The argument belongs to the caller. A separately bound literal
            // and a requirement in another module each own their own span.
            const Span k_Use = CallableArgumentSpan(*e, f, p).value_or(e->m_Span);
            Diagnostic diagnostic{code, std::move(message), k_Use, m_S.Locate(k_Use)};
            if (const auto* literal = callback->m_Literal)
            {
                const auto* owner = FindDeclarationOwner(m_Program, *literal);
                if (owner && (owner != &m_Unit || literal->m_Span.m_Start < k_Use.m_Start ||
                              literal->m_Span.m_End > k_Use.m_End))
                {
                    diagnostic.m_Related.push_back({owner->m_Source->Locate(literal->m_Span), "closure defined here"});
                }
            }
            if (const auto* owner = FindDeclarationOwner(m_Program, f))
            {
                diagnostic.m_Related.push_back({owner->m_Source->Locate(p.m_Span), "callable bound declared here"});
            }
            RecordStop(m_S, std::move(diagnostic));
        };
        // R6a.7 slice 3 (spec 14): a c opaque type has no size or value, so `rd<T>(p: T*)`
        // inferred from a `Tally*` must not bind T to it (the body reads and binds a T).
        if (argument.m_Form == Type::Form::Named && !argument.m_Args)
        {
            if (const auto k_Opaque = m_Program.m_Structures->find(argument.m_Name);
                k_Opaque != m_Program.m_Structures->end() && k_Opaque->second->m_COpaque)
            {
                FailNonthrowing(m_S, "E0607",
                                "c opaque type '" + k_Opaque->second->m_Name +
                                    "' has no size or value; it cannot bind type parameter '" + p.m_Name + "' of '" +
                                    e->m_Text + "' (use it behind a pointer)",
                                e->m_Span);
                return {};
            }
        }
        // SA.6: a type parameter argument is Copy when its own declaration says so (Copy or
        // Plain), the rule CheckInstanceBounds uses (`dup<T: Copy>` calling `c.get()`).
        const GenericParam* declared =
            argument.m_Form == Type::Form::Parameter ? ScopeTypeParameter(m_Program, argument) : nullptr;
        if (p.m_CopyBound && !(declared ? declared->m_CopyBound || declared->m_PlainBound : argument.Copyable()))
        {
            k_Unmet("Copy", "E0102");
            return {};
        }
        if (p.m_FnSignature)
        {
            const auto k_Required = SubstituteSignature(f, *p.m_FnSignature, bound);
            if (Aborted())
            {
                return {};
            }
            if (!MeetsFnBound(p, k_Required, argument))
            {
                const auto k_Callback = ResolveFnConformance(argument);
                k_Unmet(std::string(p.m_FnBoundOnce      ? "FnOnce"
                                    : p.m_FnBoundMutable ? "FnMut"
                                                         : "Fn") +
                            DisplayType(k_Required).substr(2) + (p.m_FnBoundLending ? " from self" : ""),
                        "E0414", {}, k_Callback ? &*k_Callback : nullptr);
                return {};
            }
        }
        if (p.m_PlainBound && !PlainType(m_Program, argument))
        {
            k_Unmet("Plain", "E0832");
            return {};
        }
        if (p.m_ShareBound && !MarkerType(m_Program, argument, true))
        {
            k_Unmet("Share", "E0863");
            return {};
        }
        if (p.m_TransferBound && !MarkerType(m_Program, argument, false))
        {
            k_Unmet("Transfer", "E0863");
            return {};
        }
        if (p.m_ReloadSafeBound && !MarkerType(m_Program, argument, MarkerKind::ReloadSafe))
        {
            k_Unmet("ReloadSafe", "E0864");
            return {};
        }
        if (p.m_RecordBound && !IsMetaRecord(m_Program, argument) && !IsSelfRecordOk(argument))
        {
            k_Unmet("meta::Record", "E0102");
            return {};
        }
        if (p.m_EnumBound && !IsMetaEnum(m_Program, argument) && !IsSelfEnumOk(argument))
        {
            k_Unmet("meta::Enum", "E0102");
            return {};
        }
        if (p.m_NoDropBound && !SatisfiesNoDrop(argument, declared))
        {
            k_Unmet("NoDrop", "E0102");
            return {};
        }
        if (p.m_OwnedBound && !SatisfiesOwned(argument, declared))
        {
            k_Unmet("Owned", "E0102");
            return {};
        }
        // H9.2 (spec 14): a dylib symbol is a C code pointer or a raw data pointer; any other
        // F would read the address as a value of the wrong shape. A parameter argument (a
        // generic body) is checked where its instance is made.
        if (f.m_ForeignSymbol && argument.m_Form != Type::Form::Parameter && !argument.CFnPointer() &&
            !argument.Pointer())
        {
            FailNonthrowing(m_S, "E0872",
                            "type " + DisplayType(argument) + " cannot be a dylib symbol: '" + e->m_Text +
                                "' takes an `extern C fn(..)` pointer type or a raw pointer "
                                "(`T*` / `const T*`)",
                            e->m_Span);
            return {};
        }
        if (f.m_ForeignTable && argument.m_Form != Type::Form::Parameter)
        {
            LinkTableCheck(argument, e->m_Span, e->m_Text);
            if (Aborted())
            {
                return {};
            }
        }
        if (m_Program.ReflectRole(f) == ReflectRole::Query && argument.m_Form != Type::Form::Parameter)
        {
            ReflectCheck(argument, e->m_Span);
            if (Aborted())
            {
                return {};
            }
        }
        // R4-5 slice 3: a closure view type inferred from the expected result
        // (`let f: &mut FnMut(..) = arena.create(fn ..)`) is no value type.
        if (argument.FnInterface())
        {
            FailNonthrowing(m_S, "E0901",
                            "a closure type " + DisplayType(argument) + " cannot be the type argument '" + p.m_Name +
                                "' of '" + e->m_Text +
                                "' (only usable behind `&` / `&mut` / `own`); bind the call's result "
                                "first, then convert it",
                            e->m_Span);
            return {};
        }
        // D-C216 / D824: a Linear argument needs a `<linear P>` parameter; a plain one may
        // drop or leak it (`Shared.new(move v)` with a `<linear T>` v).
        if (std::optional<std::unordered_set<std::string_view>> seen; !p.m_Linear && HoldsLinear(argument, seen))
        {
            FailNonthrowing(m_S, "E0126",
                            "type " + DisplayType(argument) + " is linear, but '" + p.m_Name + "' in '" + e->m_Text +
                                "' does not admit linear types (declare `<linear " + p.m_Name + ">`)",
                            e->m_Span);
            return {};
        }
        for (size_t j = 0; j < p.m_Interfaces.size(); ++j)
        {
            const auto* interface = p.m_Interfaces[j].second;
            const auto& written = j < p.m_InterfaceArgs.size() ? p.m_InterfaceArgs[j] : std::vector<Type>{};
            if (!SatisfiesBound(m_Program, argument, interface, written))
            {
                k_Unmet(BoundDisplay(m_Program, interface, written), "E0414",
                        MissingBoundHint(m_Program, argument, interface));
                return {};
            }
            CheckOutputIsSelf(m_Program, p, j, argument, "'" + e->m_Text + "'", m_S, e->m_Span);
            if (Aborted())
            {
                return {};
            }
        }
        // DF.3a (D122): a borrowed argument needs a `<ref P>` parameter (a plain one may
        // store it anywhere). A closure bound implies `ref` (D122, d3). After the bound
        // checks (D762): an argument that meets no bound reports that first (E0414).
        if (!p.m_Ref && !p.m_OwnedBound && !p.m_FnSignature && StoresBorrow(argument))
        {
            RejectBorrowedArgument(m_Program, m_S, e->m_Span, p, argument, e->m_Text,
                                   FindDeclarationOwner(m_Program, f), true, CallableArgumentSpan(*e, f, p));
            return {};
        }
        if (!p.m_Ref && p.m_FnSignature && p.m_TransferBound && StoresBorrow(argument))
        {
            // D861: a Transfer closure bound takes owned closures only.
            std::string message = "closure for '";
            message += p.m_Name;
            message += "' in '";
            message += e->m_Text;
            message += "' borrows its captures, but a Transfer closure may outlive this frame "
                       "(another thread runs it); move them in with `fn [move x, ..]`";
            auto diagnostic = DiagnosticRules::error(
                m_S, DiagnosticRules::borrow_transfer_capture, e->m_Span, std::move(message), "pass-closure",
                "Pass a closure whose captures own their data for the lifetime of the task.");
            diagnostic.m_Facts->m_Place = p.m_Name;
            RecordStop(m_S, std::move(diagnostic));
            return {};
        }
    }
    for (size_t i = 0; i < e->m_Args.size(); ++i)
    {
        const auto k_Want = Substitute(f, f.m_Parameters[i].m_Type, bound);
        if (Aborted())
        {
            return {};
        }
        if (checked[i])
        {
            Coerce(e->m_Args[i], k_Want);
        }
        else if (instance && i == 0)
        {
            Receiver(e->m_Args[i], k_Want);
        }
        else if (k_Operands && k_Want.Reference())
        {
            // R5c.1 slice 3: `a == b` on a generic instance (`ArrayList<i32>`) passes `b`
            // as `&b`, as the non-generic operator path does.
            const auto k_Given = Hint(e->m_Args[i]);
            if (Aborted())
            {
                return {};
            }
            if (k_Given && k_Given->Reference())
            {
                Expression(e->m_Args[i]);
            }
            else
            {
                Expression(e->m_Args[i], *k_Want.m_Element);
            }
            if (Aborted())
            {
                return {};
            }
            Receiver(e->m_Args[i], k_Want);
        }
        else
        {
            Expression(e->m_Args[i], k_Want);
        }
        if (Aborted())
        {
            return {};
        }
    }
    // R4c c4 (D116): record the instance; a concrete one links by its mangled name now, one
    // inside a generic body (args mention our own parameters) when its clone substitutes.
    auto call = std::make_shared<InstanceCall>();
    call->m_Generic = &f;
    bool concrete = true;
    for (const auto& argument : bound)
    {
        call->m_Args.push_back(argument.value_or(Type{}));
        concrete = concrete && !NeedsSubstitution(call->m_Args.back());
    }
    if (concrete)
    {
        e->m_LinkName = InstanceLinkName(f.m_LinkName, call->m_Args);
        if (!m_Program.m_Navigating && !f.m_Builtin)
        {
            m_ConcreteGenericCalls.push_back({&f, call->m_Args, &m_Unit, e->m_Span});
        }
    }
    else if (m_CurrentFunction && !m_CurrentFunction->m_Generics.empty() && !m_Program.m_Navigating && !f.m_Builtin)
    {
        m_GenericCallEdges.push_back({m_CurrentFunction, &f, call->m_Args});
    }
    {
        const EffectCaptureScope k_FxScope(m_Program);
        if (auto effect = k_FxScope.Recorder())
        {
            effect->FunctionArgs(SummaryEffect::GenericCall, f, call->m_Args, concrete);
        }
        e->m_InstanceCall = std::move(call);
    }
    Type made = SubstituteCallResult(*e, f, bound);
    if (Aborted())
    {
        return {};
    }
    if (!NeedsSubstitution(made) && !f.m_Generics.empty())
    {
        ValidateInstantiatedBorrowResult(m_Program, m_S, e->m_Span, f, made);
        if (Aborted())
        {
            return {};
        }
    }
    // R8.1: `R fails E` with R bound here names a result shape nothing spelled yet
    // (`Result<i32, i32>`); register it so a match on the call finds its enum. Also when it
    // names the caller's own parameters (`JoinHandle<T> fails io::Error` in a generic body:
    // E9000 "invalid map<K, T> key" at the match before r8-3).
    if (made.m_Form == Type::Form::Result && !m_Program.m_Enumerations->contains(made.m_Name))
    {
        made = ResolveResultShape(m_Program, m_Unit, made, e->m_Span);
        if (Aborted())
        {
            return {};
        }
    }
    // H4.2: `Atomic<f32>.new(..)` makes its instance here, with no written `Atomic<f32>`
    // type for make_instance to check (the only way to a value, so E0860 stays complete).
    if (const Structure* atomic = AtomicStructure(made))
    {
        if (const auto k_Why = AtomicLockFree(m_Program, atomic->m_InstanceArgs[0]); !k_Why.empty())
        {
            FailNonthrowing(m_S, "E0860", k_Why, e->m_Span);
            return {};
        }
    }
    return made;
}

} // namespace Agni
