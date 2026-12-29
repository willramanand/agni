#include "sema/CheckerInternal.hpp"
#include "sema/check/CallDefaults.hpp"
#include "sema/conformance/InterfaceGraph.hpp"
#include "sema/inference/Evidence.hpp"
#include "sema/inference/ExpectedType.hpp"
#include "sema/inference/Explain.hpp"
#include "sema/inference/NumericPolicy.hpp"
#include "sema/inference/Obligations.hpp"
#include "sema/inference/SlotIndex.hpp"
#include "sema/inference/Unify.hpp"
#include "sema/inference/WorkBudget.hpp"

#include <algorithm>
#include <cstddef>
#include <map>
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
    return Agni::LengthMentionsUnbound(f, e, bound);
}
auto Checker::MentionsUnbound(const Function& f, const Type& t, const Bindings& bound) const -> bool
{
    return Agni::MentionsUnbound(m_Program, f, t, bound);
}
// R4c c5: an instance's template and arguments (null for any other type).
auto Checker::InstanceParts(const Type& t) const -> std::pair<const void*, const std::vector<Type>*>
{
    return Agni::InstanceParts(m_Program, t);
}
// Returns `T` when `t` is an instantiated `std::collection::array_list::ArrayList<T>`.
auto Checker::ArrayListElement(const Type& t) const -> const Type*
{
    return Agni::ArrayListElement(m_Program, t);
}
// Binds the unbound parameters `pattern` mentions from `actual`; false on a shape clash or
// a conflicting earlier binding. `&T` also matches `&mut X` (the call reborrows).
auto Checker::Unify(const Function& f, const Type& pattern, const Type& actual, Bindings& bound) -> bool
{
    const UnifyHooks k_Hooks{
        m_Program,
        [this](const Type& a, const Type& b)
        {
            return MatchDefaultSelfTypes(a, b);
        },
        [this](const Function& fn, const Type& t, const Bindings& b)
        {
            return Substitute(fn, t, b);
        },
        [this]()
        {
            return Aborted();
        },
    };
    return UnifyTypes(k_Hooks, f, pattern, actual, bound);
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
    const bool k_Beta = m_Module.m_LanguageMode == LanguageMode::Beta2026;
    const bool k_Operands = std::exchange(m_GenericOperator, false); // nested calls: plain
    const size_t k_WrittenCount = e->m_Args.size();
    Bindings bound(f.m_Generics.size());
    InferenceEvidence evidence;
    evidence.m_SubjectName = e->m_Text;
    evidence.m_Site = e->m_Span;
    InferenceLimits limits;
    InferenceStats stats;
    const UnifyHooks k_UnifyHooks{
        m_Program,
        [this](const Type& a, const Type& b)
        {
            return MatchDefaultSelfTypes(a, b);
        },
        [this](const Function& fn, const Type& t, const Bindings& b)
        {
            return Substitute(fn, t, b);
        },
        [this]()
        {
            return Aborted();
        },
    };
    const auto k_BindList = [&](const TypeArguments& written, bool onType) -> bool
    {
        // D476: args written on the type (`Pair<u8>.make()`) bind the template's params;
        // args on the method (`p.m<T>()`) bind the method's own.
        // L7.3: synthetic `$Fn*` bounds from bare `f: FnMut(..)` params are always inferred.
        const GenericSlotPlan k_Plan = BuildGenericSlotPlan(f, onType);
        const auto k_Slots = MapWrittenTypeArgs(k_Plan, written.size(), k_Beta);
        if (!k_Slots)
        {
            const bool k_TooMany = k_Beta && written.size() > k_Plan.m_VisibleCount;
            const Span k_ErrSpan =
                k_TooMany
                    ? Span{written[k_Plan.m_VisibleCount].m_Span.m_Start, written.back().m_Span.m_End}
                    : (onType && !written.empty() ? Span{written.front().m_Span.m_Start, written.back().m_Span.m_End}
                                                  : GenericNameSpan(m_S, *e));
            if (k_TooMany)
            {
                FailNonthrowing(m_S, "E0102",
                                "too many type arguments for '" + e->m_Text + "': expected at most " +
                                    std::to_string(k_Plan.m_VisibleCount) + (onType ? " on its type" : "") + ", got " +
                                    std::to_string(written.size()),
                                k_ErrSpan);
            }
            else
            {
                // D459: D115 names an E04xx code, not indexed yet; E0102 until it lands.
                FailNonthrowing(m_S, "E0102",
                                "'" + e->m_Text + "' takes " + std::to_string(k_Plan.m_VisibleCount) +
                                    " type argument" + (k_Plan.m_VisibleCount == 1 ? "" : "s") +
                                    (onType ? " on its type" : "") + ", got " + std::to_string(written.size()),
                                k_ErrSpan);
            }
            return false;
        }
        for (size_t wi = 0; wi < written.size(); ++wi)
        {
            const size_t k_Slot = (*k_Slots)[wi];
            const auto& param = f.m_Generics[k_Slot];
            if (k_Beta && !written[wi].m_Value && !written[wi].m_Resolved &&
                written[wi].m_Type.m_Form == Type::Form::Named && written[wi].m_Type.m_Name == "_")
            {
                const bool k_BoundUnderscore =
                    FindVisibleAlias(m_Program, m_Unit, "_").has_value() ||
                    m_Program.m_Structures->contains(m_Module.m_Name + "._") ||
                    m_Program.m_Enumerations->contains(m_Module.m_Name + "._") ||
                    ScopeTypeParameter(m_Program, Type{"_"}) != nullptr ||
                    (m_CurrentFunction && std::ranges::any_of(m_CurrentFunction->m_Generics,
                                                              [](const GenericParam& gp)
                                                              {
                                                                  return !gp.m_ConstType && gp.m_Name == "_";
                                                              }));
                if (!k_BoundUnderscore)
                {
                    FailNonthrowing(
                        m_S, "E0102",
                        "'_' is not a type-argument placeholder; omit trailing type arguments to infer them",
                        written[wi].m_Span);
                    return false;
                }
            }
            if (param.m_ConstType)
            {
                if (written[wi].m_Resolved)
                {
                    bound[k_Slot] = written[wi].m_Type;
                }
                else
                {
                    const LocalNames k_Locals = LocalBindingNames(m_Scopes);
                    bound[k_Slot] = ConstTypeArgument(m_Program, m_Unit, param, e->m_Text, written[wi], &k_Locals);
                    if (Aborted())
                    {
                        return false;
                    }
                }
                if (k_Beta && bound[k_Slot])
                {
                    evidence.RecordSlot(k_Slot, param.m_Name, *bound[k_Slot],
                                        {EvidenceKind::ExplicitTypeArg, written[wi].m_Span, {}, 0, false}, true);
                }
                continue;
            }
            if (written[wi].m_Value)
            {
                FailNonthrowing(m_S, "E0102",
                                "type parameter '" + param.m_Name + "' of '" + e->m_Text +
                                    "' takes a type, not a constant",
                                written[wi].m_Span);
                return false;
            }
            const bool k_UninitArg =
                onType && ((f.m_MethodType && f.m_MethodType->m_Traits && f.m_MethodType->m_Traits->m_NeverDrops) ||
                           (f.m_Result.m_Traits && f.m_Result.m_Traits->m_NeverDrops));
            const UninitLinearArrayScope k_UninitScope(k_UninitArg);
            bound[k_Slot] = written[wi].m_Resolved
                                ? written[wi].m_Type
                                : ResolveLocalType(m_Program, m_Unit, m_Scopes, written[wi].m_Type, written[wi].m_Span);
            if (Aborted())
            {
                return false;
            }
            if (k_Beta && bound[k_Slot])
            {
                evidence.RecordSlot(k_Slot, param.m_Name, *bound[k_Slot],
                                    {EvidenceKind::ExplicitTypeArg, written[wi].m_Span, {}, 0, false}, false);
            }
        }
        return true;
    };
    if (e->m_OwnerTypeArgs && !k_BindList(*e->m_OwnerTypeArgs, true))
    {
        return {};
    }
    if (e->m_TypeArgs && !k_BindList(*e->m_TypeArgs, e->m_OwnerTypeArgs ? false : e->m_TypeArgsOnType))
    {
        return {};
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
        const EvidenceOrigin k_RecvOrigin{EvidenceKind::Receiver, e->m_Args[0]->m_Span, "receiver", 0, false};
        // Caller types are rigid with respect to callee's fresh instantiation slots even when
        // self-recursion or same-owner methods share `m_ParameterScope`; keep occursCheck off here.
        const bool k_RecvOk =
            k_Beta ? UnifyTypes(k_UnifyHooks, f, pattern, told, bound, &evidence, &k_RecvOrigin, &stats, &limits, false)
                   : Unify(f, pattern, told, bound);
        if (!k_RecvOk)
        {
            if (Aborted())
            {
                return {};
            }
            if (k_Beta && evidence.m_BudgetExceeded)
            {
                FailNonthrowing(m_S, "E0102", ExplainBudgetExceeded(evidence), e->m_Args[0]->m_Span);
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
        const Type k_RawExpected = k_Beta ? PeelAwaitExpected(*expected) : *expected;
        const bool k_IsTryOpt = k_Beta && IsProjectedExpected(k_RawExpected) && k_RawExpected.m_Error &&
                                IsTryOptionalType(*k_RawExpected.m_Error);
        const bool k_SkipAnyErr = k_Beta && IsProjectedExpected(k_RawExpected) && k_RawExpected.m_Error &&
                                  IsAnyErrorType(*k_RawExpected.m_Error) && f.m_Result.m_Form != Type::Form::Result;
        const bool k_SkipTryOpt = k_IsTryOpt && f.m_Result.m_Form != Type::Form::Optional;
        const Type k_ResultExpected = k_IsTryOpt && k_RawExpected.m_Element
                                          ? Type::Compose(Type::Form::Optional, *k_RawExpected.m_Element)
                                          : k_RawExpected;
        if (!k_SkipAnyErr && !k_SkipTryOpt)
        {
            // A clash is not an error here: the ordinary result check reports it.
            Bindings trial = bound;
            if (k_Beta)
            {
                const EvidenceOrigin k_ExpOrigin{EvidenceKind::ExpectedResult, e->m_Span, "expected result type", 0,
                                                 false};
                InferenceEvidence trialEvidence = evidence;
                if (UnifyTypes(k_UnifyHooks, f, f.m_Result, k_ResultExpected, trial, &trialEvidence, &k_ExpOrigin,
                               &stats, &limits, false))
                {
                    bound = std::move(trial);
                    evidence = std::move(trialEvidence);
                }
                else if (trialEvidence.m_BudgetExceeded)
                {
                    FailNonthrowing(m_S, "E0102", ExplainBudgetExceeded(trialEvidence), e->m_Span);
                    return {};
                }
            }
            else if (Unify(f, f.m_Result, *expected, trial))
            {
                bound = std::move(trial);
            }
            if (Aborted())
            {
                return {};
            }
        }
    }
    std::vector<bool> checked(k_WrittenCount, false);
    // A bare generic call argument (`make()`) cannot tell its own parameters alone; it waits
    // for the other arguments, then takes the substituted parameter type as its expected one.
    const auto k_BareGenericCall = [&](const E& arg)
    {
        if (arg->m_Kind != Expr::Kind::Call || arg->m_TypeArgs || arg->m_OwnerTypeArgs ||
            arg->m_Text.find_last_of('.') != std::string::npos)
        {
            return false;
        }
        const auto* g = FindFunction(arg->m_Text, arg->m_Span);
        return g && !g->m_Generics.empty() && NeedsSubstitution(g->m_Result);
    };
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
        if (told)
        {
            if (k_Beta)
            {
                EvidenceOrigin origin{EvidenceKind::Argument, e->m_Args[i]->m_Span, {}, i, true};
                if (e->m_Args[i]->m_Kind == Expr::Kind::Name && !e->m_Args[i]->m_Text.empty())
                {
                    origin.m_Label =
                        "argument '" + e->m_Args[i]->m_Text + "' (" + DisplayDiagnosticType(m_Program, *told) + ")";
                }
                InferenceEvidence trialEvidence = evidence;
                if (UnifyTypes(k_UnifyHooks, f, pattern, *told, trial, &trialEvidence, &origin, &stats, &limits, false))
                {
                    bound = std::move(trial);
                    evidence = std::move(trialEvidence);
                }
                else if (trialEvidence.m_BudgetExceeded)
                {
                    evidence = std::move(trialEvidence);
                    FailNonthrowing(m_S, "E0102", ExplainBudgetExceeded(evidence), e->m_Args[i]->m_Span);
                    return false;
                }
            }
            else if (Unify(f, pattern, *told, trial))
            {
                bound = std::move(trial);
            }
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
                if (parameter.FnInterface())
                {
                    const std::string k_Spelled = parameter.m_Name.Str();
                    ifaceKind = k_Spelled.substr(0, k_Spelled.find('('));
                }
            }
            else if ((parameter.Reference() || parameter.m_Form == Type::Form::Owner) && parameter.m_Element &&
                     parameter.m_Element->FnInterface())
            {
                boundSig = parameter.m_Element.get();
                const std::string k_Spelled = parameter.m_Element->m_Name.Str();
                ifaceKind = k_Spelled.substr(0, k_Spelled.find('('));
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
        const bool k_Fit = k_Beta ? [&]
        {
            const EvidenceOrigin k_Origin{EvidenceKind::Argument, e->m_Args[i]->m_Span, {}, i, true};
            return UnifyTypes(k_UnifyHooks, f, pattern, e->m_Args[i]->m_Type, bound, &evidence, &k_Origin, &stats,
                              &limits, false);
        }()
                                  : Unify(f, pattern, e->m_Args[i]->m_Type, bound);
        if (!k_Fit)
        {
            if (Aborted())
            {
                return false;
            }
            if (k_Beta && evidence.m_BudgetExceeded)
            {
                FailNonthrowing(m_S, "E0102", ExplainBudgetExceeded(evidence), e->m_Args[i]->m_Span);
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
    if (!k_Beta)
    {
        std::vector<size_t> deferred;
        for (size_t i = 0; i < k_WrittenCount; ++i)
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
    }
    else
    {
        // Edition 3 (§5.6, §5.7, §6.1, §8.4): order-independent worklist inference over
        // written arguments only (omitted defaults contribute zero evidence — V09).
        ObligationQueue queue;
        const auto k_CollectUnboundSlots = [&](const auto& self, const Type& t, const Bindings& b,
                                               std::vector<size_t>& out) -> void
        {
            if (t.m_Form == Type::Form::Parameter)
            {
                if (const auto k_Idx = ParameterIndex(f, t); k_Idx && *k_Idx < b.size() && !b[*k_Idx])
                {
                    out.push_back(*k_Idx);
                }
                return;
            }
            if (t.m_Traits && t.m_Traits->m_Parametric)
            {
                auto [_, args] = Agni::InstanceParts(m_Program, t);
                if (args)
                {
                    for (const auto& a : *args)
                    {
                        self(self, a, b, out);
                    }
                }
            }
            if (t.m_Form == Type::Form::Array && t.m_LengthExpr)
            {
                const auto k_CollectLen = [&](const auto& lenSelf, const Expr& le) -> void
                {
                    if (le.m_Kind == Expr::Kind::Name)
                    {
                        if (const auto k_Idx = GenericParameterIndex(f, Type{le.m_Text});
                            k_Idx && *k_Idx < b.size() && !b[*k_Idx])
                        {
                            out.push_back(*k_Idx);
                        }
                        return;
                    }
                    for (const auto& child : le.m_Args)
                    {
                        if (child)
                        {
                            lenSelf(lenSelf, *child);
                        }
                    }
                };
                k_CollectLen(k_CollectLen, *t.m_LengthExpr);
            }
            if (t.m_Params)
            {
                for (const auto& pt : *t.m_Params)
                {
                    self(self, pt, b, out);
                }
            }
            if (t.m_Element)
            {
                self(self, *t.m_Element, b, out);
            }
            if (t.m_Error)
            {
                self(self, *t.m_Error, b, out);
            }
        };
        const auto k_WaitSlotsFor = [&](const Type& pattern) -> std::vector<size_t>
        {
            std::vector<size_t> slots;
            k_CollectUnboundSlots(k_CollectUnboundSlots, pattern, bound, slots);
            std::ranges::sort(slots);
            slots.erase(std::unique(slots.begin(), slots.end()), slots.end());
            return slots;
        };
        const auto k_ClosureParamSlots = [&](size_t argIndex) -> std::pair<bool, std::vector<size_t>>
        {
            const Type& pattern = f.m_Parameters[argIndex].m_Type;
            const auto& arg = *e->m_Args[argIndex];
            const bool k_Borrowed = pattern.Reference() && arg.m_Kind == Expr::Kind::Borrow;
            const auto& value = k_Borrowed ? *arg.m_Args[0] : arg;
            const auto& parameter = k_Borrowed ? *pattern.m_Element : pattern;
            const Function* cl = k_ClosureLit(value);
            if (!cl)
            {
                return {false, {}};
            }
            const Type* boundSig = nullptr;
            if (parameter.m_Form == Type::Form::Parameter)
            {
                const auto k_Index = ParameterIndex(f, parameter);
                if (k_Index && f.m_Generics[*k_Index].m_FnSignature)
                {
                    boundSig = &*f.m_Generics[*k_Index].m_FnSignature;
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
            }
            if (!boundSig || !boundSig->m_Params)
            {
                return {false, {}};
            }
            std::vector<size_t> paramSlots;
            for (const auto& sp : *boundSig->m_Params)
            {
                k_CollectUnboundSlots(k_CollectUnboundSlots, sp, bound, paramSlots);
            }
            std::ranges::sort(paramSlots);
            paramSlots.erase(std::unique(paramSlots.begin(), paramSlots.end()), paramSlots.end());
            return {true, std::move(paramSlots)};
        };
        const auto k_WakeDiff = [&](const Bindings& prev, const Bindings& next)
        {
            for (size_t s = 0; s < prev.size() && s < next.size(); ++s)
            {
                if (!prev[s] && next[s])
                {
                    queue.WakeSlot(s);
                }
            }
        };
        const auto k_BoundMask = [&]() -> std::vector<bool>
        {
            std::vector<bool> mask;
            mask.reserve(bound.size());
            for (const auto& slot : bound)
            {
                mask.push_back(slot.has_value());
            }
            return mask;
        };
        const auto k_WakeMaskDiff = [&](const std::vector<bool>& prevMask)
        {
            for (size_t s = 0; s < prevMask.size() && s < bound.size(); ++s)
            {
                if (!prevMask[s] && bound[s])
                {
                    queue.WakeSlot(s);
                }
            }
        };
        const auto k_LiteralText = [](const Expr& lit) -> std::string
        {
            if (lit.m_Kind == Expr::Kind::Unary && lit.m_Text == "-" && !lit.m_Args.empty() && lit.m_Args[0])
            {
                return "-" + lit.m_Args[0]->m_Text;
            }
            return lit.m_Text;
        };
        const auto k_NumericRangeProvenance = [&](const Type& pattern) -> std::string
        {
            for (size_t s = 0; s < f.m_Generics.size(); ++s)
            {
                if (!bound[s])
                {
                    continue;
                }
                const auto k_Orig = evidence.SlotOrigin(s);
                if (!k_Orig)
                {
                    continue;
                }
                bool mentioned = false;
                const auto k_Search = [&](const auto& self, const Type& t) -> void
                {
                    if (mentioned)
                    {
                        return;
                    }
                    if (t.m_Form == Type::Form::Parameter)
                    {
                        if (ParameterIndex(f, t) == s)
                        {
                            mentioned = true;
                        }
                        return;
                    }
                    if (t.m_Traits && t.m_Traits->m_Parametric)
                    {
                        auto [_, args] = Agni::InstanceParts(m_Program, t);
                        if (args)
                        {
                            for (const auto& a : *args)
                            {
                                self(self, a);
                            }
                        }
                    }
                    if (t.m_Args)
                    {
                        for (const auto& a : *t.m_Args)
                        {
                            if (!a.m_Value)
                            {
                                self(self, a.m_Type);
                            }
                        }
                    }
                    if (t.m_Params)
                    {
                        for (const auto& pt : *t.m_Params)
                        {
                            self(self, pt);
                        }
                    }
                    if (t.m_Element)
                    {
                        self(self, *t.m_Element);
                    }
                    if (t.m_Error)
                    {
                        self(self, *t.m_Error);
                    }
                };
                k_Search(k_Search, pattern);
                if (mentioned)
                {
                    return " (inferred from " + FormatOriginClause(*k_Orig) + ")";
                }
            }
            return {};
        };
        const auto k_AddObligation = [&](ObligationKind kind, size_t argIdx, std::vector<size_t> waits) -> bool
        {
            const auto k_Id = queue.Add(kind, e->m_Args[argIdx]->m_Span, std::move(waits),
                                        static_cast<uint64_t>(argIdx), &stats, &limits);
            if (!k_Id)
            {
                evidence.RecordBudgetExceeded("pending obligation budget exceeded");
                FailNonthrowing(m_S, "E0102", ExplainBudgetExceeded(evidence), e->m_Span);
                return false;
            }
            return true;
        };
        // Phase 2: Read-only fact gathering + deferral (no runtime effects, no literal defaults).
        for (size_t i = 0; i < k_WrittenCount; ++i)
        {
            const Type& pattern = f.m_Parameters[i].m_Type;
            if (instance && i == 0)
            {
                continue;
            }
            const auto& arg = *e->m_Args[i];
            if (!MentionsUnbound(f, pattern, bound))
            {
                // Keep numeric range provenance order-independent (`f(count_u8, 300)` == `f(300, count_u8)`).
                if (NeedsSubstitution(pattern) && LiteralCategory(arg).has_value())
                {
                    if (!k_AddObligation(ObligationKind::DeferredNumeric, i, {}))
                    {
                        return {};
                    }
                }
                continue;
            }
            std::vector<size_t> waits = k_WaitSlotsFor(pattern);
            if (LiteralCategory(arg).has_value())
            {
                if (!k_AddObligation(ObligationKind::DeferredNumeric, i, std::move(waits)))
                {
                    return {};
                }
                continue;
            }
            if (IsDeferrableInferenceExpr(arg))
            {
                if (!k_AddObligation(ObligationKind::DeferredContextual, i, std::move(waits)))
                {
                    return {};
                }
                continue;
            }
            if (k_BareGenericCall(e->m_Args[i]))
            {
                if (!k_AddObligation(ObligationKind::DeferredCall, i, std::move(waits)))
                {
                    return {};
                }
                continue;
            }
            const bool k_Borrowed = pattern.Reference() && arg.m_Kind == Expr::Kind::Borrow;
            const auto& value = k_Borrowed ? *arg.m_Args[0] : arg;
            if (const Function* cl = k_ClosureLit(value))
            {
                auto [hasSig, paramWaits] = k_ClosureParamSlots(i);
                const bool k_OmitsResult = cl->m_InferClosureResult ||
                                           (cl->m_Result.m_Form == Type::Form::Named && cl->m_Result.m_Name.Empty());
                if (hasSig && (!paramWaits.empty() || k_OmitsResult))
                {
                    if (!k_AddObligation(ObligationKind::DeferredClosure, i,
                                         paramWaits.empty() ? std::move(waits) : std::move(paramWaits)))
                    {
                        return {};
                    }
                    continue;
                }
            }
            struct HintScope
            {
                bool& m_Flag;
                bool m_Outer;
                explicit HintScope(bool& flag) : m_Flag(flag), m_Outer(flag)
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
                return {};
            }
            if (told)
            {
                EvidenceOrigin origin{EvidenceKind::Argument, e->m_Args[i]->m_Span, {}, i, true};
                if (arg.m_Kind == Expr::Kind::Name && !arg.m_Text.empty())
                {
                    origin.m_Label = "argument '" + arg.m_Text + "' (" + DisplayDiagnosticType(m_Program, *told) + ")";
                }
                const Bindings k_Prev = bound;
                Bindings trial = bound;
                InferenceEvidence trialEvidence = evidence;
                if (UnifyTypes(k_UnifyHooks, f, pattern, *told, trial, &trialEvidence, &origin, &stats, &limits, false))
                {
                    bound = std::move(trial);
                    evidence = std::move(trialEvidence);
                    k_WakeDiff(k_Prev, bound);
                }
                else if (trialEvidence.m_BudgetExceeded)
                {
                    evidence = std::move(trialEvidence);
                    FailNonthrowing(m_S, "E0102", ExplainBudgetExceeded(evidence), e->m_Args[i]->m_Span);
                    return {};
                }
                else if (trialEvidence.m_Conflict)
                {
                    evidence = std::move(trialEvidence);
                    FailNonthrowing(m_S, "E0102", ExplainTypeConflict(m_Program, evidence), e->m_Args[i]->m_Span);
                    return {};
                }
            }
            if (MentionsUnbound(f, pattern, bound))
            {
                std::vector<size_t> remWaits = k_WaitSlotsFor(pattern);
                if (!k_AddObligation(ObligationKind::DeferredCall, i, std::move(remWaits)))
                {
                    return {};
                }
            }
        }
        // Ensure strict source-order checking (G11): an expression may only be checked during
        // inference once every non-pure predecessor argument has already been checked.
        const auto k_IsPureUnchecked = [](const Expr& arg) -> bool
        {
            return LiteralCategory(arg).has_value() || arg.m_Kind == Expr::Kind::Boolean ||
                   arg.m_Kind == Expr::Kind::Null;
        };
        const auto k_CanCheckNow = [&](size_t argIdx) -> bool
        {
            for (size_t p = 0; p < argIdx; ++p)
            {
                if ((instance && p == 0) || checked[p])
                {
                    continue;
                }
                if (!k_IsPureUnchecked(*e->m_Args[p]))
                {
                    return false;
                }
            }
            return true;
        };
        const auto k_ExtractFnSignatures = [&]() -> bool
        {
            const Bindings k_Prev = bound;
            for (size_t s = 0; s < f.m_Generics.size(); ++s)
            {
                const auto& gp = f.m_Generics[s];
                if (gp.m_FnSignature && bound[s] && MentionsUnbound(f, *gp.m_FnSignature, bound))
                {
                    if (const auto k_Told = FnArgumentSignature(*bound[s]))
                    {
                        Bindings trial = bound;
                        if (Unify(f, *gp.m_FnSignature, *k_Told, trial))
                        {
                            bound = std::move(trial);
                        }
                        if (Aborted())
                        {
                            return false;
                        }
                    }
                }
            }
            k_WakeDiff(k_Prev, bound);
            return true;
        };
        // Phase 3: Worklist drain (order-independent resolution).
        const auto k_DrainWorklist = [&]() -> bool
        {
            while (true)
            {
                const auto k_Ready = queue.TakeReady();
                if (k_Ready.empty())
                {
                    return true;
                }
                for (const ObligationId k_Id : k_Ready)
                {
                    const Obligation* ob = queue.Get(k_Id);
                    if (!ob || ob->m_Done)
                    {
                        continue;
                    }
                    if (!stats.TryConsumeConstraintFiring(limits))
                    {
                        evidence.RecordBudgetExceeded("constraint firing budget exceeded");
                        FailNonthrowing(m_S, "E0102", ExplainBudgetExceeded(evidence), ob->m_Span);
                        return false;
                    }
                    const auto k_ArgIdx = static_cast<size_t>(ob->m_Payload);
                    const Type& pattern = f.m_Parameters[k_ArgIdx].m_Type;
                    if (ob->m_Kind == ObligationKind::DeferredNumeric)
                    {
                        if (MentionsUnbound(f, pattern, bound))
                        {
                            if (!queue.Requeue(k_Id, k_WaitSlotsFor(pattern), &stats, &limits))
                            {
                                evidence.RecordBudgetExceeded("obligation retry limit exceeded");
                                FailNonthrowing(m_S, "E0102", ExplainBudgetExceeded(evidence), ob->m_Span);
                                return false;
                            }
                            continue;
                        }
                        Type want = Substitute(f, pattern, bound);
                        if (Aborted())
                        {
                            return false;
                        }
                        if (want.m_Form == Type::Form::Optional && want.m_Element)
                        {
                            want = *want.m_Element;
                        }
                        if (want.Numeric())
                        {
                            const auto k_Cat = LiteralCategory(*e->m_Args[k_ArgIdx]);
                            if (k_Cat && !CheckLiteralFits(m_Program, *e->m_Args[k_ArgIdx], want, false, nullptr))
                            {
                                FailNonthrowing(m_S, "E0102",
                                                FormatNumericRangeDiagnostic(m_Program, *k_Cat, want,
                                                                             k_LiteralText(*e->m_Args[k_ArgIdx])) +
                                                    k_NumericRangeProvenance(pattern),
                                                e->m_Args[k_ArgIdx]->m_Span);
                                return false;
                            }
                        }
                        queue.Complete(k_Id);
                        continue;
                    }
                    if (ob->m_Kind == ObligationKind::DeferredContextual)
                    {
                        if (MentionsUnbound(f, pattern, bound))
                        {
                            if (!queue.Requeue(k_Id, k_WaitSlotsFor(pattern), &stats, &limits))
                            {
                                evidence.RecordBudgetExceeded("obligation retry limit exceeded");
                                FailNonthrowing(m_S, "E0102", ExplainBudgetExceeded(evidence), ob->m_Span);
                                return false;
                            }
                            continue;
                        }
                        queue.Complete(k_Id);
                        continue;
                    }
                    if (ob->m_Kind == ObligationKind::DeferredClosure)
                    {
                        auto [hasSig, paramWaits] = k_ClosureParamSlots(k_ArgIdx);
                        if (hasSig && !paramWaits.empty())
                        {
                            if (!queue.Requeue(k_Id, std::move(paramWaits), &stats, &limits))
                            {
                                evidence.RecordBudgetExceeded("obligation retry limit exceeded");
                                FailNonthrowing(m_S, "E0102", ExplainBudgetExceeded(evidence), ob->m_Span);
                                return false;
                            }
                            continue;
                        }
                        if (!k_CanCheckNow(k_ArgIdx))
                        {
                            // Hold until Phase 4c checks earlier arguments in source order (G11).
                            queue.Complete(k_Id);
                            continue;
                        }
                        const std::vector<bool> k_PrevMask = k_BoundMask();
                        k_InferFrom(k_ArgIdx, false);
                        if (Aborted())
                        {
                            return false;
                        }
                        k_WakeMaskDiff(k_PrevMask);
                        queue.Complete(k_Id);
                        continue;
                    }
                    // DeferredCall: once fully bound, Phase 5 checks it in source order.
                    if (!MentionsUnbound(f, pattern, bound))
                    {
                        queue.Complete(k_Id);
                        continue;
                    }
                    if (!queue.Requeue(k_Id, k_WaitSlotsFor(pattern), &stats, &limits))
                    {
                        evidence.RecordBudgetExceeded("obligation retry limit exceeded");
                        FailNonthrowing(m_S, "E0102", ExplainBudgetExceeded(evidence), ob->m_Span);
                        return false;
                    }
                }
            }
        };
        const auto k_RunSourceOrderDeferred = [&](bool requireClosureParamsBound) -> bool
        {
            const auto k_NeedsInferenceCheck = [&](size_t idx) -> bool
            {
                if ((instance && idx == 0) || checked[idx])
                {
                    return false;
                }
                const Type& pat = f.m_Parameters[idx].m_Type;
                if (!MentionsUnbound(f, pat, bound))
                {
                    return false;
                }
                const Expr& argExpr = *e->m_Args[idx];
                if (LiteralCategory(argExpr).has_value() || IsContextualValueExpr(argExpr) ||
                    (requireClosureParamsBound && IsDeferrableInferenceExpr(argExpr)))
                {
                    return false;
                }
                if (requireClosureParamsBound)
                {
                    const bool k_Borrowed = pat.Reference() && argExpr.m_Kind == Expr::Kind::Borrow;
                    const Expr& val = k_Borrowed ? *argExpr.m_Args[0] : argExpr;
                    if (k_ClosureLit(val))
                    {
                        auto [hasSig, paramWaits] = k_ClosureParamSlots(idx);
                        if (hasSig && !paramWaits.empty())
                        {
                            return false;
                        }
                    }
                }
                return true;
            };
            size_t lastNeeded = 0;
            bool anyNeeded = false;
            for (size_t i = 0; i < k_WrittenCount; ++i)
            {
                if (k_NeedsInferenceCheck(i))
                {
                    lastNeeded = i;
                    anyNeeded = true;
                }
            }
            if (!anyNeeded)
            {
                return true;
            }
            for (size_t i = 0; i <= lastNeeded; ++i)
            {
                if ((instance && i == 0) || checked[i])
                {
                    continue;
                }
                const Expr& argExpr = *e->m_Args[i];
                const Type& pat = f.m_Parameters[i].m_Type;
                if (LiteralCategory(argExpr).has_value())
                {
                    continue;
                }
                if (MentionsUnbound(f, pat, bound))
                {
                    if (IsContextualValueExpr(argExpr))
                    {
                        continue;
                    }
                    if (!k_NeedsInferenceCheck(i))
                    {
                        break;
                    }
                    const std::vector<bool> k_PrevMask = k_BoundMask();
                    k_InferFrom(i, false);
                    if (Aborted())
                    {
                        return false;
                    }
                    k_WakeMaskDiff(k_PrevMask);
                    if (!k_ExtractFnSignatures() || !k_DrainWorklist())
                    {
                        return false;
                    }
                }
                else
                {
                    // Check already-bound predecessor in strict source order before checking later
                    // inference arguments (G11: move in arg 0 before use in arg 1).
                    const Type k_Want = Substitute(f, pat, bound);
                    if (Aborted())
                    {
                        return false;
                    }
                    Expression(e->m_Args[i], k_Want);
                    if (Aborted())
                    {
                        return false;
                    }
                    checked[i] = true;
                }
            }
            return true;
        };
        if (!k_DrainWorklist())
        {
            return {};
        }
        // Phase 4c (before defaults and numeric fallback): run remaining non-numeric obligations
        // in strict source order and extract R8.1 Fn signatures before defaults or fallbacks apply.
        if (!k_ExtractFnSignatures() || !k_DrainWorklist())
        {
            return {};
        }
        if (!k_RunSourceOrderDeferred(true))
        {
            return {};
        }
        if (!k_ExtractFnSignatures() || !k_DrainWorklist())
        {
            return {};
        }
        // Phase 4a: Declared generic parameter defaults (only after stronger evidence settles).
        {
            const Bindings k_Prev = bound;
            for (size_t s = 0; s < f.m_Generics.size(); ++s)
            {
                if (!bound[s] && f.m_Generics[s].m_DefaultType && !f.m_Generics[s].m_DefaultType->m_Name.Empty() &&
                    f.m_Generics[s].m_DefaultType->m_Name != "Self")
                {
                    const Type k_DefType = *f.m_Generics[s].m_DefaultType;
                    if (!MentionsUnbound(f, k_DefType, bound))
                    {
                        bound[s] = Substitute(f, k_DefType, bound);
                        if (Aborted())
                        {
                            return {};
                        }
                        evidence.RecordSlot(
                            s, f.m_Generics[s].m_Name, *bound[s],
                            {EvidenceKind::GenericDefault, f.m_Generics[s].m_Span, "generic default", 0, false}, false);
                    }
                }
            }
            k_WakeDiff(k_Prev, bound);
            if (!k_DrainWorklist())
            {
                return {};
            }
        }
        // Phase 4b: Numeric literal fallback ONLY after non-numeric evidence, defaults, and
        // Fn signatures settle. Prioritize float literals over integer literals so
        // `maximum(10, 1.5)` and `maximum(1.5, 10)` agree on f64.
        for (const NumericCategory k_Pass : {NumericCategory::Float, NumericCategory::Integer})
        {
            for (size_t i = 0; i < k_WrittenCount; ++i)
            {
                const Type& pattern = f.m_Parameters[i].m_Type;
                if ((instance && i == 0) || !MentionsUnbound(f, pattern, bound))
                {
                    continue;
                }
                const auto k_Cat = LiteralCategory(*e->m_Args[i]);
                if (!k_Cat || *k_Cat != k_Pass)
                {
                    continue;
                }
                Type numPattern = pattern;
                while (numPattern.m_Form == Type::Form::Optional || numPattern.Reference())
                {
                    if (!numPattern.m_Element)
                    {
                        break;
                    }
                    numPattern = *numPattern.m_Element;
                }
                const Bindings k_Prev = bound;
                Bindings trial = bound;
                InferenceEvidence trialEvidence = evidence;
                const EvidenceOrigin k_FallbackOrigin{EvidenceKind::NumericFallback, e->m_Args[i]->m_Span,
                                                      "numeric fallback", i, true};
                if (UnifyTypes(k_UnifyHooks, f, numPattern, DefaultNumericType(*k_Cat), trial, &trialEvidence,
                               &k_FallbackOrigin, &stats, &limits, false))
                {
                    bound = std::move(trial);
                    evidence = std::move(trialEvidence);
                    k_WakeDiff(k_Prev, bound);
                    if (!k_DrainWorklist())
                    {
                        return {};
                    }
                }
                else if (trialEvidence.m_BudgetExceeded)
                {
                    evidence = std::move(trialEvidence);
                    FailNonthrowing(m_S, "E0102", ExplainBudgetExceeded(evidence), e->m_Args[i]->m_Span);
                    return {};
                }
            }
        }
        // Post-fallback pass: unblock any closures whose parameter types were bound by numeric
        // fallback (e.g. `apply(fn(x) => x + 1, 10)`), still in strict source order.
        if (!k_RunSourceOrderDeferred(false) || !k_ExtractFnSignatures() || !k_DrainWorklist())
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
    // FR-885: When `P` is already inferred and implements `I<Args>` uniquely for unbound
    // type parameters mentioned in `Args`, infer those parameters from the conformance.
    std::vector<std::string> ambiguityNotes(f.m_Generics.size());
    {
        constexpr size_t k_MaxParentSearchDepth = 32;
        const auto k_InterfaceMightReach = [](const Interface* start, const Interface* target) -> bool
        {
            if (!start || !target || start->m_Poisoned || target->m_Poisoned)
            {
                return false;
            }
            struct Node
            {
                const Interface* m_Iface = nullptr;
                size_t m_Depth = 0;
            };
            std::vector<Node> work{{start, 0}};
            std::vector<const Interface*> seen;
            while (!work.empty())
            {
                const Node k_Cur = work.back();
                work.pop_back();
                if (!k_Cur.m_Iface || k_Cur.m_Iface->m_Poisoned)
                {
                    continue;
                }
                if (k_Cur.m_Iface == target)
                {
                    return true;
                }
                if (k_Cur.m_Depth >= k_MaxParentSearchDepth || std::ranges::find(seen, k_Cur.m_Iface) != seen.end())
                {
                    continue;
                }
                seen.push_back(k_Cur.m_Iface);
                for (const auto& parent : k_Cur.m_Iface->m_Parents)
                {
                    if (parent.m_Resolved && !parent.m_Resolved->m_Poisoned)
                    {
                        work.push_back({parent.m_Resolved, k_Cur.m_Depth + 1});
                    }
                }
            }
            return false;
        };
        const auto k_TargetInstanceArgs = [&](const Type& target) -> std::vector<Type>
        {
            std::vector<Type> out;
            if (target.m_Form == Type::Form::Optional && target.m_Element)
            {
                out.push_back(*target.m_Element);
            }
            else if (target.m_Form == Type::Form::Result && target.m_Element && target.m_Error)
            {
                out.push_back(*target.m_Element);
                out.push_back(*target.m_Error);
            }
            else if (target.Slice() && target.m_Form == Type::Form::SharedReference && target.m_Element &&
                     target.m_Element->m_Element)
            {
                out.push_back(*target.m_Element->m_Element);
            }
            else if (const auto k_S = m_Program.m_Structures->find(target.m_Name);
                     k_S != m_Program.m_Structures->end() && !k_S->second->m_InstanceArgs.empty())
            {
                out = k_S->second->m_InstanceArgs;
            }
            else if (const auto k_E = m_Program.m_Enumerations->find(target.m_Name);
                     k_E != m_Program.m_Enumerations->end() && !k_E->second->m_InstanceArgs.empty())
            {
                out = k_E->second->m_InstanceArgs;
            }
            else if (target.m_Args && !target.m_Args->empty())
            {
                out.reserve(target.m_Args->size());
                for (const auto& a : *target.m_Args)
                {
                    out.push_back(a.m_Type);
                }
            }
            return out;
        };
        const auto k_FillDefaults = [&](Unit& unit, const Interface& iface, const std::vector<Type>& given,
                                        const Type& selfType, Span span) -> std::optional<std::vector<Type>>
        {
            std::vector<Type> full = given;
            if (full.size() < iface.m_Generics.size())
            {
                const DeprecatedSuppressGuard k_DepGuard(true);
                Unit* declaring = FindInterfaceUnit(m_Program, iface);
                for (size_t k = full.size(); k < iface.m_Generics.size(); ++k)
                {
                    const auto& def = iface.m_Generics[k].m_DefaultType;
                    if (!def)
                    {
                        break;
                    }
                    if (def->m_Form == Type::Form::Named && def->m_Name == "Self" && !def->m_Args)
                    {
                        full.push_back(selfType);
                    }
                    else
                    {
                        Type resolved = ResolveType(m_Program, declaring ? *declaring : unit, *def, span);
                        if (Aborted())
                        {
                            return std::nullopt;
                        }
                        full.push_back(std::move(resolved));
                    }
                }
            }
            return full;
        };
        struct CandidateBinding
        {
            Bindings m_Bound;
            std::string m_Display;
            std::vector<size_t> m_NewSlots;
        };
        for (size_t pass = 0; pass < f.m_Generics.size(); ++pass)
        {
            bool progress = false;
            std::vector<std::string> passAmbiguity(f.m_Generics.size());
            for (size_t i = 0; i < f.m_Generics.size(); ++i)
            {
                const auto& p = f.m_Generics[i];
                if (!bound[i] || p.m_ConstType)
                {
                    continue;
                }
                const Type k_Target = *bound[i];
                const std::string k_Key = ConformanceKey(m_Program, k_Target);
                for (size_t j = 0; j < p.m_Interfaces.size(); ++j)
                {
                    const auto* interface = p.m_Interfaces[j].second;
                    if (!interface || interface->m_Poisoned || interface->m_Generics.empty())
                    {
                        continue;
                    }
                    const auto& writtenArgs = j < p.m_InterfaceArgs.size() ? p.m_InterfaceArgs[j] : std::vector<Type>{};
                    if (writtenArgs.empty())
                    {
                        continue;
                    }
                    const bool k_HasUnbound = std::ranges::any_of(writtenArgs,
                                                                  [&](const Type& arg)
                                                                  {
                                                                      return MentionsUnbound(f, arg, bound);
                                                                  });
                    if (!k_HasUnbound)
                    {
                        continue;
                    }
                    const auto k_FilledWritten = k_FillDefaults(m_Unit, *interface, writtenArgs, k_Target, e->m_Span);
                    if (!k_FilledWritten)
                    {
                        return {};
                    }
                    const std::vector<Type>& fullWrittenArgs = *k_FilledWritten;
                    std::map<std::string, CandidateBinding> candidates;
                    const auto k_TryCandidate = [&](const std::vector<Type>& candidateArgs) -> bool
                    {
                        if (candidateArgs.size() != fullWrittenArgs.size())
                        {
                            return true;
                        }
                        Bindings trial = bound;
                        for (size_t k = 0; k < fullWrittenArgs.size(); ++k)
                        {
                            if ((k < interface->m_Generics.size() && interface->m_Generics[k].m_ConstType.HasValue()) ||
                                IsConstArgument(fullWrittenArgs[k]) || IsConstArgument(candidateArgs[k]))
                            {
                                continue;
                            }
                            if (!Unify(f, fullWrittenArgs[k], candidateArgs[k], trial))
                            {
                                return !Aborted();
                            }
                            if (Aborted())
                            {
                                return false;
                            }
                        }
                        for (size_t k = 0; k < fullWrittenArgs.size(); ++k)
                        {
                            if ((k < interface->m_Generics.size() && interface->m_Generics[k].m_ConstType.HasValue()) ||
                                IsConstArgument(fullWrittenArgs[k]) || IsConstArgument(candidateArgs[k]))
                            {
                                continue;
                            }
                            const Type k_ExpectedArg = Substitute(f, fullWrittenArgs[k], trial);
                            if (Aborted())
                            {
                                return false;
                            }
                            if (k_ExpectedArg != candidateArgs[k])
                            {
                                return true;
                            }
                        }
                        std::string slotKey;
                        std::vector<size_t> newSlots;
                        for (size_t s = 0; s < f.m_Generics.size(); ++s)
                        {
                            if (!bound[s] && trial[s])
                            {
                                newSlots.push_back(s);
                                slotKey += std::to_string(s) + '=' + DisplayType(*trial[s]) + ';';
                            }
                        }
                        if (newSlots.empty() || candidates.contains(slotKey))
                        {
                            return true;
                        }
                        const bool k_Valid = SatisfiesBound(m_Program, k_Target, interface, candidateArgs);
                        if (Aborted())
                        {
                            return false;
                        }
                        if (!k_Valid)
                        {
                            return true;
                        }
                        candidates.emplace(std::move(slotKey),
                                           CandidateBinding{std::move(trial),
                                                            BoundDisplay(m_Program, interface, candidateArgs),
                                                            std::move(newSlots)});
                        return true;
                    };
                    if (k_Target.m_Form == Type::Form::Parameter)
                    {
                        bool ok = true;
                        EachNamedParameter(
                            ActiveTypeParameters(m_Program), k_Target.m_Name.Str(),
                            [&](const GenericParam& gp)
                            {
                                if (!ok)
                                {
                                    return;
                                }
                                for (size_t bj = 0; bj < gp.m_Interfaces.size(); ++bj)
                                {
                                    const auto* gpIface = gp.m_Interfaces[bj].second;
                                    if (!gpIface || !k_InterfaceMightReach(gpIface, interface))
                                    {
                                        continue;
                                    }
                                    const auto& rawArgs =
                                        bj < gp.m_InterfaceArgs.size() ? gp.m_InterfaceArgs[bj] : std::vector<Type>{};
                                    auto filled = k_FillDefaults(m_Unit, *gpIface, rawArgs, k_Target, e->m_Span);
                                    if (!filled)
                                    {
                                        ok = false;
                                        return;
                                    }
                                    if (gpIface == interface)
                                    {
                                        if (!k_TryCandidate(*filled))
                                        {
                                            ok = false;
                                            return;
                                        }
                                    }
                                    else
                                    {
                                        const auto k_Parents =
                                            CollectTransitiveParents(*gpIface, *filled, m_Program, &k_Target);
                                        if (Aborted())
                                        {
                                            ok = false;
                                            return;
                                        }
                                        for (const auto& reach : k_Parents)
                                        {
                                            if (reach.m_Interface == interface && !k_TryCandidate(reach.m_Args))
                                            {
                                                ok = false;
                                                return;
                                            }
                                        }
                                    }
                                }
                            });
                        if (!ok || Aborted())
                        {
                            return {};
                        }
                    }
                    else
                    {
                        if (BuiltinOperatorConformance(m_Program, k_Target, interface) &&
                            std::ranges::none_of(interface->m_Generics,
                                                 [](const GenericParam& g)
                                                 {
                                                     return g.m_ConstType.HasValue();
                                                 }))
                        {
                            const std::vector<Type> k_BuiltinArgs(interface->m_Generics.size(), k_Target);
                            if (!k_TryCandidate(k_BuiltinArgs))
                            {
                                return {};
                            }
                        }
                        if (m_Program.m_Conformances.contains({interface, k_Key}))
                        {
                            const std::vector<Type> k_InstanceArgs = k_TargetInstanceArgs(k_Target);
                            const auto k_VisitDecl = [&](Unit& declUnit, const Type& declTarget, const Type& ifaceType,
                                                         Span declSpan,
                                                         const std::vector<GenericParam>* ownerGenerics) -> bool
                            {
                                const bool k_IsTemplate = ownerGenerics && !ownerGenerics->empty();
                                if (k_IsTemplate)
                                {
                                    if (ConformanceKey(m_Program, declTarget) != k_Key ||
                                        k_InstanceArgs.size() < ownerGenerics->size())
                                    {
                                        return true;
                                    }
                                    for (size_t gi = 0; gi < ownerGenerics->size(); ++gi)
                                    {
                                        const auto& og = (*ownerGenerics)[gi];
                                        if (og.m_ConstType.HasValue())
                                        {
                                            continue;
                                        }
                                        for (size_t bj = 0; bj < og.m_Interfaces.size(); ++bj)
                                        {
                                            const auto* condIface = og.m_Interfaces[bj].second;
                                            if (!condIface || condIface->m_Poisoned)
                                            {
                                                return true;
                                            }
                                            std::vector<Type> condArgs;
                                            if (bj < og.m_InterfaceArgs.size())
                                            {
                                                condArgs.reserve(og.m_InterfaceArgs[bj].size());
                                                for (const auto& ca : og.m_InterfaceArgs[bj])
                                                {
                                                    if (NeedsSubstitution(ca))
                                                    {
                                                        condArgs.push_back(SubstituteTypeParams(
                                                            m_Program, *ownerGenerics, k_InstanceArgs, ca));
                                                        if (Aborted())
                                                        {
                                                            return false;
                                                        }
                                                    }
                                                    else
                                                    {
                                                        condArgs.push_back(ca);
                                                    }
                                                }
                                            }
                                            if (!SatisfiesBound(m_Program, k_InstanceArgs[gi], condIface, condArgs))
                                            {
                                                return !Aborted();
                                            }
                                            if (Aborted())
                                            {
                                                return false;
                                            }
                                        }
                                    }
                                }
                                else if (declTarget != k_Target)
                                {
                                    return true;
                                }
                                const Interface* declIface = FindWrittenInterface(m_Program, declUnit, ifaceType);
                                if (!declIface || !k_InterfaceMightReach(declIface, interface))
                                {
                                    return true;
                                }
                                const size_t k_Given = ifaceType.m_Args ? ifaceType.m_Args->size() : 0;
                                if (k_Given > declIface->m_Generics.size())
                                {
                                    return true;
                                }
                                std::vector<Type> resolvedArgs;
                                resolvedArgs.reserve(declIface->m_Generics.size());
                                {
                                    const DeprecatedSuppressGuard k_DepGuard(true);
                                    std::optional<TypeParameters> scope;
                                    if (k_IsTemplate)
                                    {
                                        scope.emplace(m_Program, *ownerGenerics);
                                    }
                                    for (size_t k = 0; k < k_Given; ++k)
                                    {
                                        const auto& rawArg = (*ifaceType.m_Args)[k];
                                        if (rawArg.m_Value)
                                        {
                                            return true;
                                        }
                                        Type resolved = ResolveType(m_Program, declUnit, rawArg.m_Type, declSpan);
                                        if (Aborted())
                                        {
                                            return false;
                                        }
                                        if (k_IsTemplate)
                                        {
                                            resolved = SubstituteTypeParams(m_Program, *ownerGenerics, k_InstanceArgs,
                                                                            resolved);
                                            if (Aborted())
                                            {
                                                return false;
                                            }
                                        }
                                        resolvedArgs.push_back(std::move(resolved));
                                    }
                                }
                                auto filled = k_FillDefaults(declUnit, *declIface, resolvedArgs, k_Target, declSpan);
                                if (!filled)
                                {
                                    return false;
                                }
                                if (declIface == interface)
                                {
                                    return k_TryCandidate(*filled);
                                }
                                const auto k_Parents =
                                    CollectTransitiveParents(*declIface, *filled, m_Program, &k_Target);
                                if (Aborted())
                                {
                                    return false;
                                }
                                for (const auto& reach : k_Parents)
                                {
                                    if (reach.m_Interface == interface && !k_TryCandidate(reach.m_Args))
                                    {
                                        return false;
                                    }
                                }
                                return true;
                            };
                            for (const auto& uPtr : m_Program.m_Units)
                            {
                                if (!uPtr)
                                {
                                    continue;
                                }
                                auto& declMod = uPtr->m_Module;
                                for (const auto& decl : declMod.m_Conformances)
                                {
                                    if (decl.m_Statement || decl.m_Poisoned || decl.m_Negated || !decl.m_ResolvedTarget)
                                    {
                                        continue;
                                    }
                                    const std::vector<GenericParam>* ownerGenerics = nullptr;
                                    if (decl.m_Owner)
                                    {
                                        ownerGenerics = decl.m_OwnerEnumeration
                                                            ? &declMod.m_Enumerations[*decl.m_Owner].m_Generics
                                                            : &declMod.m_Structures[*decl.m_Owner].m_Generics;
                                    }
                                    if ((!ownerGenerics || ownerGenerics->empty()) && !decl.m_StatementGenerics.empty())
                                    {
                                        ownerGenerics = &decl.m_StatementGenerics;
                                    }
                                    if (!k_VisitDecl(*uPtr, *decl.m_ResolvedTarget, decl.m_InterfaceType,
                                                     decl.m_InterfaceSpan, ownerGenerics))
                                    {
                                        return {};
                                    }
                                }
                                for (const auto& sr : declMod.m_StatementRecords)
                                {
                                    if (sr.m_Poisoned || !sr.m_ResolvedTarget)
                                    {
                                        continue;
                                    }
                                    const std::vector<GenericParam>* ownerGenerics =
                                        sr.m_StatementGenerics.empty() ? nullptr : &sr.m_StatementGenerics;
                                    if (!k_VisitDecl(*uPtr, *sr.m_ResolvedTarget, sr.m_InterfaceType,
                                                     sr.m_InterfaceSpan, ownerGenerics))
                                    {
                                        return {};
                                    }
                                }
                            }
                        }
                    }
                    if (candidates.size() == 1)
                    {
                        auto& chosen = candidates.begin()->second;
                        if (k_Beta)
                        {
                            for (const size_t k_Slot : chosen.m_NewSlots)
                            {
                                if (chosen.m_Bound[k_Slot])
                                {
                                    evidence.RecordSlot(k_Slot, f.m_Generics[k_Slot].m_Name, *chosen.m_Bound[k_Slot],
                                                        EvidenceOrigin{EvidenceKind::Projection, e->m_Span,
                                                                       "conformance " + chosen.m_Display, i, false},
                                                        f.m_Generics[k_Slot].m_ConstType.HasValue());
                                }
                            }
                        }
                        bound = std::move(chosen.m_Bound);
                        progress = true;
                    }
                    else if (candidates.size() >= 2)
                    {
                        std::string note = DisplayDiagnosticType(m_Program, k_Target) + " implements ";
                        bool first = true;
                        for (const auto& [k_SlotKey, k_Cand] : candidates)
                        {
                            if (!first)
                            {
                                note += ", ";
                            }
                            first = false;
                            note += k_Cand.m_Display;
                        }
                        for (const auto& [k_SlotKey, k_Cand] : candidates)
                        {
                            for (const size_t k_Slot : k_Cand.m_NewSlots)
                            {
                                if (passAmbiguity[k_Slot].empty())
                                {
                                    passAmbiguity[k_Slot] = note;
                                }
                            }
                        }
                    }
                }
            }
            ambiguityNotes = std::move(passAmbiguity);
            if (!progress)
            {
                break;
            }
        }
    }
    for (size_t i = 0; i < f.m_Generics.size(); ++i)
    {
        if (!bound[i])
        {
            const bool k_HasUnnamedInit =
                std::ranges::any_of(e->m_Args,
                                    [](const E& arg)
                                    {
                                        return arg && arg->m_Kind == Expr::Kind::Initializer && arg->m_Text.empty();
                                    });
            if (k_Beta)
            {
                evidence.m_HasUnnamedInitializerArg = k_HasUnnamedInit;
                std::string message = ExplainUnresolvedSlot(m_Program, evidence, f.m_Generics[i].m_Name);
                if (!ambiguityNotes[i].empty())
                {
                    message += "; " + ambiguityNotes[i];
                }
                FailNonthrowing(m_S, "E0102", std::move(message), e->m_Span);
            }
            else
            {
                // D459: D115 names an E04xx code, not indexed yet.
                std::string message = std::string("cannot infer ") + (f.m_Generics[i].m_ConstType ? "const" : "type") +
                                      " parameter '" + f.m_Generics[i].m_Name + "' of '" + e->m_Text +
                                      "'; write it explicitly: " + e->m_Text + "<..>(..)";
                if (!ambiguityNotes[i].empty())
                {
                    message += "; " + ambiguityNotes[i];
                }
                if (k_HasUnnamedInit)
                {
                    message += "; write an explicit record type (e.g. 'TypeName { ... }') or an explicit type argument "
                               "('" +
                               e->m_Text + "<TypeName>(...)')";
                }
                FailNonthrowing(m_S, "E0102", std::move(message), e->m_Span);
            }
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
            std::vector<Type> resolvedArgs;
            const std::vector<Type>* boundArgs = &written;
            if (!written.empty())
            {
                resolvedArgs.reserve(written.size());
                bool substituted = false;
                for (const auto& arg : written)
                {
                    if (NeedsSubstitution(arg))
                    {
                        Type sub = Substitute(f, arg, bound);
                        if (Aborted())
                        {
                            return {};
                        }
                        resolvedArgs.push_back(std::move(sub));
                        substituted = true;
                    }
                    else
                    {
                        resolvedArgs.push_back(arg);
                    }
                }
                if (substituted)
                {
                    boundArgs = &resolvedArgs;
                }
            }
            if (!SatisfiesBound(m_Program, argument, interface, *boundArgs))
            {
                k_Unmet(BoundDisplay(m_Program, interface, *boundArgs), "E0414",
                        MissingBoundHint(m_Program, argument, interface));
                return {};
            }
            if (boundArgs == &resolvedArgs)
            {
                GenericParam substitutedParam = p;
                if (j < substitutedParam.m_InterfaceArgs.size())
                {
                    substitutedParam.m_InterfaceArgs[j] = resolvedArgs;
                }
                CheckOutputIsSelf(m_Program, substitutedParam, j, argument, "'" + e->m_Text + "'", m_S, e->m_Span);
            }
            else
            {
                CheckOutputIsSelf(m_Program, p, j, argument, "'" + e->m_Text + "'", m_S, e->m_Span);
            }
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
            auto diagnostic = DiagnosticRules::Error(
                m_S, DiagnosticRules::k_BorrowTransferCapture, e->m_Span, std::move(message), "pass-closure",
                "Pass a closure whose captures own their data for the lifetime of the task.");
            diagnostic.m_Facts->m_Place = p.m_Name;
            RecordStop(m_S, std::move(diagnostic));
            return {};
        }
    }
    // Edition 3 (§5.10, V09): expand omitted trailing parameter defaults ONLY after generic
    // inference and bound checks settle, so defaults contribute zero inference evidence.
    if (k_Beta && !f.m_DynInterface && !f.m_BoundInterface && HasParameterDefaults(f) &&
        e->m_Args.size() < f.m_Parameters.size())
    {
        const size_t k_ExpandedStart = e->m_Args.size();
        ExpandTrailingCallDefaults(*e, f, k_ExpandedStart);
        for (size_t di = k_ExpandedStart; di < e->m_Args.size(); ++di)
        {
            InvalidateHintTree(*e->m_Args[di]);
        }
        checked.resize(e->m_Args.size(), false);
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
