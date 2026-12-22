#include "sema/inference/Unify.hpp"

#include <algorithm>
#include <cstddef>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "model/Ast.hpp"
#include "model/Function.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "sema/AssociatedTypes.hpp"
#include "sema/Substitution.hpp"
#include "sema/generics/Bindings.hpp"
#include "sema/generics/Parameters.hpp"
#include "sema/inference/Evidence.hpp"
#include "sema/inference/WorkBudget.hpp"
#include "sema/types/LengthFolding.hpp"

namespace Agni
{

namespace
{

auto OccursInLengthExpr(const Program& program, const Function& f, size_t slotIndex, const Expr& e,
                        const Bindings& bound, std::string_view paramScope, std::vector<bool>& visited) -> bool;

auto OccursInTypeImpl(const Program& program, const Function& f, size_t slotIndex, const Type& candidate,
                      const Bindings& bound, std::string_view paramScope, std::vector<bool>& visited) -> bool
{
    if (candidate.m_Form == Type::Form::Parameter)
    {
        const auto k_Index = GenericParameterIndex(f, candidate);
        if (!k_Index || *k_Index >= f.m_Generics.size())
        {
            return false;
        }
        const auto& slotScope = f.m_Generics[*k_Index].m_Type.m_ParameterScope;
        const bool k_SlotScopeMatches =
            slotScope.Empty() || candidate.m_ParameterScope.Empty() || candidate.m_ParameterScope == slotScope;
        if (!k_SlotScopeMatches)
        {
            return false;
        }
        const bool k_ScopeMatches =
            paramScope.empty() || candidate.m_ParameterScope.Empty() || candidate.m_ParameterScope.Str() == paramScope;
        if (*k_Index == slotIndex && k_ScopeMatches)
        {
            return true;
        }
        if (*k_Index < bound.size() && !visited[*k_Index])
        {
            const auto& mapped = bound[*k_Index];
            if (mapped.has_value())
            {
                visited[*k_Index] = true;
                const bool k_Found = OccursInTypeImpl(program, f, slotIndex, *mapped, bound, paramScope, visited);
                visited[*k_Index] = false;
                return k_Found;
            }
        }
        return false;
    }
    if (candidate.m_Form == Type::Form::Named && candidate.m_Traits && candidate.m_Traits->m_Parametric)
    {
        const auto [k_Owner, k_Args] = InstanceParts(program, candidate);
        if (k_Owner && k_Args)
        {
            for (const auto& arg : *k_Args)
            {
                if (OccursInTypeImpl(program, f, slotIndex, arg, bound, paramScope, visited))
                {
                    return true;
                }
            }
        }
    }
    if (candidate.m_Form == Type::Form::Array && candidate.m_LengthExpr &&
        OccursInLengthExpr(program, f, slotIndex, *candidate.m_LengthExpr, bound, paramScope, visited))
    {
        return true;
    }
    if (candidate.m_Params)
    {
        for (const auto& param : *candidate.m_Params)
        {
            if (OccursInTypeImpl(program, f, slotIndex, param, bound, paramScope, visited))
            {
                return true;
            }
        }
    }
    if (candidate.m_Element &&
        OccursInTypeImpl(program, f, slotIndex, *candidate.m_Element, bound, paramScope, visited))
    {
        return true;
    }
    if (candidate.m_Error && OccursInTypeImpl(program, f, slotIndex, *candidate.m_Error, bound, paramScope, visited))
    {
        return true;
    }
    return false;
}

auto OccursInLengthExpr(const Program& program, const Function& f, size_t slotIndex, const Expr& e,
                        const Bindings& bound, std::string_view paramScope, std::vector<bool>& visited) -> bool
{
    if (slotIndex >= f.m_Generics.size())
    {
        return false;
    }
    if (e.m_Kind == Expr::Kind::Name)
    {
        const auto k_Index = GenericParameterIndex(f, Type{e.m_Text});
        if (!k_Index)
        {
            return false;
        }
        if (*k_Index == slotIndex)
        {
            return true;
        }
        if (*k_Index < bound.size() && !visited[*k_Index])
        {
            const auto& mapped = bound[*k_Index];
            if (mapped.has_value())
            {
                visited[*k_Index] = true;
                const bool k_Found = OccursInTypeImpl(program, f, slotIndex, *mapped, bound, paramScope, visited);
                visited[*k_Index] = false;
                return k_Found;
            }
        }
        return false;
    }
    if (e.m_Kind == Expr::Kind::Unary && !e.m_Args.empty() && e.m_Args[0])
    {
        return OccursInLengthExpr(program, f, slotIndex, *e.m_Args[0], bound, paramScope, visited);
    }
    if (e.m_Kind == Expr::Kind::Binary)
    {
        const bool k_Left = !e.m_Args.empty() && e.m_Args[0] &&
                            OccursInLengthExpr(program, f, slotIndex, *e.m_Args[0], bound, paramScope, visited);
        const bool k_Right = e.m_Args.size() > 1 && e.m_Args[1] &&
                             OccursInLengthExpr(program, f, slotIndex, *e.m_Args[1], bound, paramScope, visited);
        return k_Left || k_Right;
    }
    return false;
}

auto ParamNameAt(const Function& f, size_t index) -> std::string
{
    return index < f.m_Generics.size() ? f.m_Generics[index].m_Name : std::string{};
}

auto OriginOrDefault(const EvidenceOrigin* origin) -> EvidenceOrigin
{
    return origin ? *origin : EvidenceOrigin{};
}

auto FirstOriginOrDefault(const InferenceEvidence& evidence, size_t slotIndex) -> EvidenceOrigin
{
    if (const EvidenceOrigin* prev = evidence.SlotOrigin(slotIndex))
    {
        return *prev;
    }
    return EvidenceOrigin{};
}

} // namespace

auto LengthMentionsUnbound(const Function& f, const Expr& e, const Bindings& bound) -> bool
{
    if (e.m_Kind == Expr::Kind::Name)
    {
        auto index = GenericParameterIndex(f, Type{e.m_Text});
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

auto MentionsUnbound(const Program& program, const Function& f, const Type& t, const Bindings& bound) -> bool
{
    if (t.m_Form == Type::Form::Parameter)
    {
        auto index = GenericParameterIndex(f, t);
        return index && !bound[*index];
    }
    if (t.m_Traits && t.m_Traits->m_Parametric)
    {
        auto [_, args] = InstanceParts(program, t);
        return args && std::any_of(args->begin(), args->end(),
                                   [&](const Type& arg)
                                   {
                                       return MentionsUnbound(program, f, arg, bound);
                                   });
    }
    if (t.m_Form == Type::Form::Array && t.m_LengthExpr && LengthMentionsUnbound(f, *t.m_LengthExpr, bound))
    {
        return true;
    }
    if (t.m_Args && std::any_of(t.m_Args->begin(), t.m_Args->end(),
                                [&](const TypeArgument& arg)
                                {
                                    return !arg.m_Value && MentionsUnbound(program, f, arg.m_Type, bound);
                                }))
    {
        return true;
    }
    if (t.m_Params && std::any_of(t.m_Params->begin(), t.m_Params->end(),
                                  [&](const Type& param)
                                  {
                                      return MentionsUnbound(program, f, param, bound);
                                  }))
    {
        return true;
    }
    return (t.m_Element && MentionsUnbound(program, f, *t.m_Element, bound)) ||
           (t.m_Error && MentionsUnbound(program, f, *t.m_Error, bound));
}

auto InstanceParts(const Program& program, const Type& t) -> std::pair<const void*, const std::vector<Type>*>
{
    if (t.m_Form != Type::Form::Named || !t.m_Traits)
    {
        return {};
    }
    static constexpr int k_TupleSentinel = 0;
    if (program.m_Structures)
    {
        if (const auto k_Found = program.m_Structures->find(t.m_Name); k_Found != program.m_Structures->end())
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
    }
    if (program.m_Enumerations)
    {
        if (const auto k_E = program.m_Enumerations->find(t.m_Name);
            k_E != program.m_Enumerations->end() && k_E->second->m_InstanceOf)
        {
            return {k_E->second->m_InstanceOf, &k_E->second->m_InstanceArgs};
        }
    }
    return {};
}

auto ArrayListElement(const Program& program, const Type& t) -> const Type*
{
    if (t.m_Form != Type::Form::Named || !program.m_Structures)
    {
        return nullptr;
    }
    const auto k_It = program.m_Structures->find(t.m_Name);
    if (k_It == program.m_Structures->end())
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

auto OccursInType(const Program& program, const Function& f, size_t slotIndex, const Type& candidate,
                  const Bindings& bound, std::string_view paramScope) -> bool
{
    if (slotIndex >= bound.size())
    {
        return false;
    }
    std::vector<bool> visited(bound.size(), false);
    visited[slotIndex] = true;
    return OccursInTypeImpl(program, f, slotIndex, candidate, bound, paramScope, visited);
}

auto UnifyTypes(const UnifyHooks& hooks, const Function& f, const Type& pattern, const Type& actual, Bindings& bound,
                InferenceEvidence* evidence, const EvidenceOrigin* origin, InferenceStats* stats,
                const InferenceLimits* limits, bool occursCheck) -> bool
{
    if (stats && limits && !stats->TryConsumeNode(*limits))
    {
        if (evidence)
        {
            evidence->RecordBudgetExceeded("inference node budget exceeded during unification");
        }
        return false;
    }
    if (hooks.m_Aborted && hooks.m_Aborted())
    {
        return false;
    }
    // Edition 3 (§5.8): `try` projects only the success payload; wildcard error binds nothing.
    if (actual.m_Form == Type::Form::Named && actual.m_Name == "$any_err")
    {
        return true;
    }
    if (pattern.m_Form == Type::Form::Parameter)
    {
        auto index = GenericParameterIndex(f, pattern);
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
            if (occursCheck && actual != pattern &&
                OccursInType(hooks.m_Program, f, k_Idx, actual, bound, pattern.m_ParameterScope.Str()))
            {
                if (evidence)
                {
                    evidence->RecordConflict(ParamNameAt(f, k_Idx), pattern, OriginOrDefault(origin), actual,
                                             OriginOrDefault(origin));
                }
                return false;
            }
            slot = actual;
            if (evidence)
            {
                evidence->RecordSlot(k_Idx, ParamNameAt(f, k_Idx), actual, OriginOrDefault(origin), false);
            }
            return true;
        }
        const bool k_Matched = *slot == actual || (hooks.m_MatchDefaultSelf && hooks.m_MatchDefaultSelf(*slot, actual));
        if (!k_Matched && evidence)
        {
            evidence->RecordConflict(ParamNameAt(f, k_Idx), *slot, FirstOriginOrDefault(*evidence, k_Idx), actual,
                                     OriginOrDefault(origin));
        }
        return k_Matched;
    }
    if (!NeedsSubstitution(pattern))
    {
        return true; // checked against the argument by the ordinary rules
    }
    if (pattern.m_Form == Type::Form::Named)
    {
        // `Pair<T, u8>` against `Pair<i32, u8>`: same template, arguments unify.
        auto [want, wantArgs] = InstanceParts(hooks.m_Program, pattern);
        auto [have, haveArgs] = InstanceParts(hooks.m_Program, actual);
        if (!want || want != have || wantArgs->size() != haveArgs->size())
        {
            return false;
        }
        for (size_t i = 0; i < wantArgs->size(); ++i)
        {
            if (!UnifyTypes(hooks, f, (*wantArgs)[i], (*haveArgs)[i], bound, evidence, origin, stats, limits,
                            occursCheck))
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
            return UnifyTypes(hooks, f, *pattern.m_Element->m_Element, *actual.m_Element->m_Element, bound, evidence,
                              origin, stats, limits, occursCheck);
        }
        if (const Type* elem = ArrayListElement(hooks.m_Program, *actual.m_Element))
        {
            return UnifyTypes(hooks, f, *pattern.m_Element->m_Element, *elem, bound, evidence, origin, stats, limits,
                              occursCheck);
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
            auto index = GenericParameterIndex(f, Type{pattern.m_LengthExpr->m_Text});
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
                    if (evidence)
                    {
                        evidence->RecordSlot(k_Idx, ParamNameAt(f, k_Idx), inferred, OriginOrDefault(origin), true);
                    }
                    slot = std::move(inferred);
                }
                else if (*slot != inferred)
                {
                    if (evidence)
                    {
                        evidence->RecordConflict(ParamNameAt(f, k_Idx), *slot, FirstOriginOrDefault(*evidence, k_Idx),
                                                 inferred, OriginOrDefault(origin));
                    }
                    return false;
                }
            }
            else if (actual.m_LengthExpr->m_Kind == Expr::Kind::Name)
            {
                const auto* p = ConstParameter(hooks.m_Program, actual.m_LengthExpr->m_Text);
                Type inferred = p ? p->m_Type : Type{actual.m_LengthExpr->m_Text};
                inferred.m_Form = Type::Form::Parameter;
                const size_t k_Idx = *index;
                auto& slot = bound[k_Idx];
                if (!slot)
                {
                    if (evidence)
                    {
                        evidence->RecordSlot(k_Idx, ParamNameAt(f, k_Idx), inferred, OriginOrDefault(origin), true);
                    }
                    slot = std::move(inferred);
                }
                else if (*slot != inferred)
                {
                    if (evidence)
                    {
                        evidence->RecordConflict(ParamNameAt(f, k_Idx), *slot, FirstOriginOrDefault(*evidence, k_Idx),
                                                 inferred, OriginOrDefault(origin));
                    }
                    return false;
                }
            }
            else
            {
                const Type k_Substituted = hooks.m_Substitute ? hooks.m_Substitute(f, pattern, bound) : pattern;
                if ((hooks.m_Aborted && hooks.m_Aborted()) || !k_Substituted.m_LengthExpr ||
                    k_Substituted.m_LengthText != actual.m_LengthText)
                {
                    return false;
                }
            }
        }
        else
        {
            const Type k_Substituted = hooks.m_Substitute ? hooks.m_Substitute(f, pattern, bound) : pattern;
            if (hooks.m_Aborted && hooks.m_Aborted())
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
            if (!UnifyTypes(hooks, f, (*pattern.m_Params)[i], (*actual.m_Params)[i], bound, evidence, origin, stats,
                            limits, occursCheck))
            {
                return false;
            }
        }
    }
    if (pattern.m_Element && (!actual.m_Element || !UnifyTypes(hooks, f, *pattern.m_Element, *actual.m_Element, bound,
                                                               evidence, origin, stats, limits, occursCheck)))
    {
        return false;
    }
    return !pattern.m_Error || (actual.m_Error && UnifyTypes(hooks, f, *pattern.m_Error, *actual.m_Error, bound,
                                                             evidence, origin, stats, limits, occursCheck));
}

} // namespace Agni
