#include "sema/passes/DeferredAssertions.hpp"

#include <cstddef>
#include <functional>
#include <iterator>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "ConstEval.hpp"
#include "ir/Builder.hpp"
#include "model/Arena.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Display.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/Interface.hpp"
#include "model/LinkName.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/generics/ConcreteCalls.hpp"
#include "sema/generics/ConstForTarget.hpp"
#include "sema/generics/VerdictBypass.hpp"
#include "sema/generics/Bindings.hpp"
#include "sema/generics/ConstEvaluation.hpp"
#include "sema/passes/DeclarationRecovery.hpp"
#include "sema/generics/Parameters.hpp"
#include "sema/passes/CSignatures.hpp"
#include "sema/passes/Units.hpp"
#include "sema/Reflection.hpp"
#include "sema/Substitution.hpp"
#include "source/SourceFile.hpp"

namespace Agni
{

namespace
{

using StaticAssertMap = std::unordered_map<const Function*, std::vector<const ProgramStaticAssertReq*>>;

auto TypeMentionsParamName(const Program& program, const Type& t, std::string_view name,
                           std::unordered_set<std::string_view>& visited, size_t depth) -> bool
{
    constexpr size_t k_MaxTypeDepth = 64;
    if (depth >= k_MaxTypeDepth)
    {
        return false;
    }
    if (t.m_Form == Type::Form::Parameter)
    {
        const std::string_view k_TypeName = t.m_Name.Str();
        return k_TypeName == name ||
               (k_TypeName.size() > name.size() && k_TypeName.starts_with(name) && k_TypeName[name.size()] == '.');
    }
    if (t.m_Element && TypeMentionsParamName(program, *t.m_Element, name, visited, depth + 1))
    {
        return true;
    }
    if (t.m_Error && TypeMentionsParamName(program, *t.m_Error, name, visited, depth + 1))
    {
        return true;
    }
    if (t.m_Params)
    {
        for (const auto& p : *t.m_Params)
        {
            if (TypeMentionsParamName(program, p, name, visited, depth + 1))
            {
                return true;
            }
        }
    }
    if (t.m_Form == Type::Form::Named && visited.insert(t.m_Name.Str()).second)
    {
        if (program.m_Structures)
        {
            if (const auto k_Found = program.m_Structures->find(t.m_Name); k_Found != program.m_Structures->end())
            {
                for (const auto& arg : k_Found->second->m_InstanceArgs)
                {
                    if (TypeMentionsParamName(program, arg, name, visited, depth + 1))
                    {
                        return true;
                    }
                }
            }
        }
        if (program.m_Enumerations)
        {
            if (const auto k_Found = program.m_Enumerations->find(t.m_Name); k_Found != program.m_Enumerations->end())
            {
                for (const auto& arg : k_Found->second->m_InstanceArgs)
                {
                    if (TypeMentionsParamName(program, arg, name, visited, depth + 1))
                    {
                        return true;
                    }
                }
            }
        }
    }
    return false;
}

auto TypeMentionsParamName(const Program& program, const Type& t, std::string_view name) -> bool
{
    std::unordered_set<std::string_view> visited;
    return TypeMentionsParamName(program, t, name, visited, 0);
}

auto ExprMentionsParamName(const Program& program, const Expr& expr, std::string_view name) -> bool
{
    if (TypeMentionsParamName(program, expr.m_Type, name))
    {
        return true;
    }
    if (expr.m_CastType.Present() && TypeMentionsParamName(program, expr.m_CastType.Get(), name))
    {
        return true;
    }
    if (expr.m_Kind == Expr::Kind::Name)
    {
        if (expr.m_BoundInterface && expr.m_Text == name)
        {
            return true;
        }
        if (expr.m_Text.size() > name.size() && expr.m_Text.starts_with(name) &&
            (expr.m_Text[name.size()] == '.' || expr.m_Text.compare(name.size(), 2, "::") == 0))
        {
            return true;
        }
    }
    if (expr.m_InstanceCall)
    {
        for (const auto& arg : expr.m_InstanceCall->m_Args)
        {
            if (TypeMentionsParamName(program, arg, name))
            {
                return true;
            }
        }
    }
    for (const auto& arg : expr.m_Args)
    {
        if (arg && ExprMentionsParamName(program, *arg, name))
        {
            return true;
        }
    }
    if (expr.m_UpdateBase && ExprMentionsParamName(program, *expr.m_UpdateBase, name))
    {
        return true;
    }
    if (expr.m_Count && ExprMentionsParamName(program, *expr.m_Count, name))
    {
        return true;
    }
    for (const auto& arm : expr.m_Arms)
    {
        if (!arm)
        {
            continue;
        }
        if ((arm->m_Guard && ExprMentionsParamName(program, *arm->m_Guard, name)) ||
            (arm->m_Expr && ExprMentionsParamName(program, *arm->m_Expr, name)))
        {
            return true;
        }
    }
    return false;
}

auto FailStaticAssert(Source& source, Span span, std::string message, const Function& fn, const std::vector<Type>& args)
    -> SemaBailKind
{
    if (args.empty())
    {
        return FailNonThrowing(source, "E0835", std::move(message), span);
    }
    Diagnostic diag;
    diag.m_Code = "E0835";
    diag.m_Message = std::move(message);
    diag.m_Span = span;
    diag.m_Location = source.Locate(span);
    std::string argsText;
    for (size_t i = 0; i < args.size(); ++i)
    {
        if (i > 0)
        {
            argsText += ", ";
        }
        argsText += DisplayType(args[i]);
    }
    const std::string k_InstNote = "instantiation: " + fn.m_Name + "<" + argsText + ">";
    diag.m_Related.emplace_back(*diag.m_Location, k_InstNote);
    auto& facts = diag.m_Facts.emplace();
    facts.m_Notes.push_back(k_InstNote);
    return RecordStop(source, std::move(diag));
}

auto ExpandConstForEdgeArgs(Program& program, const Function& caller, const std::vector<Type>& rawArgs,
                            const Bindings& bound, const ConstForRequirements& reqsByFn,
                            const std::string& siteModuleOverride = {}, bool substituteBase = true)
    -> std::vector<std::vector<Type>>
{
    std::vector<Type> baseArgs;
    baseArgs.reserve(rawArgs.size());
    bool hasParam = false;
    for (const auto& a : rawArgs)
    {
        Type sub = substituteBase ? SubstituteGeneric(program, caller, a, bound) : a;
        if (TypeMentionsParameter(sub))
        {
            hasParam = true;
        }
        baseArgs.push_back(std::move(sub));
    }
    if (!hasParam)
    {
        return {std::move(baseArgs)};
    }
    const auto k_FoundReqs = reqsByFn.find(&caller);
    if (k_FoundReqs == reqsByFn.end() || k_FoundReqs->second.empty())
    {
        return {std::move(baseArgs)};
    }
    const auto& reqs = k_FoundReqs->second;
    constexpr size_t k_MaxDepth = 16;
    constexpr size_t k_MaxExpansions = 4096;
    std::vector<std::vector<Type>> results;
    std::vector<GenericParam> loopParams;
    std::vector<Type> loopValues;
    const auto k_HasBound = [&](std::string_view name) -> bool
    {
        for (const auto& p : loopParams)
        {
            if (p.m_Name == name)
            {
                return true;
            }
        }
        return false;
    };
    const auto k_SubTarget = [&](const Type& target) -> Type
    {
        Type t = SubstituteGeneric(program, caller, target, bound);
        if (!loopParams.empty())
        {
            t = SubstituteTypeParams(program, loopParams, loopValues, t);
        }
        return t;
    };
    const auto k_Expand = [&](auto& self, const std::vector<Type>& curArgs, size_t depth) -> void
    {
        if (HasThreadBail() || results.size() >= k_MaxExpansions)
        {
            return;
        }
        bool curHasParam = false;
        for (const auto& a : curArgs)
        {
            if (TypeMentionsParameter(a))
            {
                curHasParam = true;
                break;
            }
        }
        if (!curHasParam || depth >= k_MaxDepth)
        {
            results.push_back(curArgs);
            return;
        }
        std::vector<bool> needed(reqs.size(), false);
        std::vector<bool> computed(reqs.size(), false);
        std::vector<Type> targets(reqs.size());
        for (size_t i = 0; i < reqs.size(); ++i)
        {
            const std::string& name = reqs[i].m_Bound.m_Name;
            if (name.empty() || k_HasBound(name))
            {
                continue;
            }
            for (const auto& a : curArgs)
            {
                if (TypeMentionsParamName(program, a, name))
                {
                    needed[i] = true;
                    break;
                }
            }
        }
        std::optional<std::string> chosenName;
        std::vector<size_t> chosenIndices;
        for (bool grew = true; grew && chosenIndices.empty();)
        {
            grew = false;
            for (size_t i = 0; i < reqs.size(); ++i)
            {
                if (!needed[i])
                {
                    continue;
                }
                if (chosenName && reqs[i].m_Bound.m_Name != *chosenName)
                {
                    continue;
                }
                if (!computed[i])
                {
                    targets[i] = k_SubTarget(reqs[i].m_Target);
                    if (HasThreadBail())
                    {
                        return;
                    }
                    computed[i] = true;
                }
                if (!TypeMentionsParameter(targets[i]))
                {
                    if (!chosenName)
                    {
                        chosenName = reqs[i].m_Bound.m_Name;
                    }
                    chosenIndices.push_back(i);
                }
            }
            if (!chosenIndices.empty())
            {
                break;
            }
            for (size_t j = 0; j < reqs.size(); ++j)
            {
                if (!needed[j] || !computed[j])
                {
                    continue;
                }
                for (size_t k = 0; k < reqs.size(); ++k)
                {
                    const std::string& name = reqs[k].m_Bound.m_Name;
                    if (needed[k] || name.empty() || k_HasBound(name))
                    {
                        continue;
                    }
                    if (TypeMentionsParamName(program, targets[j], name))
                    {
                        needed[k] = true;
                        grew = true;
                    }
                }
            }
        }
        if (chosenIndices.empty())
        {
            results.push_back(curArgs);
            return;
        }
        for (const size_t k_Idx : chosenIndices)
        {
            if (HasThreadBail() || results.size() >= k_MaxExpansions)
            {
                break;
            }
            const ProgramConstForReq& req = reqs[k_Idx];
            const Type& target = targets[k_Idx];
            const std::vector<GenericParam> k_OneParam{req.m_Bound};
            std::vector<Type> oneVal(1);
            loopParams.push_back(req.m_Bound);
            loopValues.emplace_back();
            const auto k_VisitField = [&](const Type& fieldType) -> void
            {
                if (HasThreadBail() || results.size() >= k_MaxExpansions)
                {
                    return;
                }
                if (!ConstForBoundMiss(program, req.m_Bound, fieldType).empty() || HasThreadBail())
                {
                    return;
                }
                oneVal[0] = fieldType;
                loopValues.back() = fieldType;
                std::vector<Type> nextArgs;
                nextArgs.reserve(curArgs.size());
                for (const auto& a : curArgs)
                {
                    nextArgs.push_back(SubstituteTypeParams(program, k_OneParam, oneVal, a));
                    if (HasThreadBail())
                    {
                        return;
                    }
                }
                self(self, nextArgs, depth + 1);
            };
            if (req.m_IsEnum)
            {
                if (const auto k_Found = program.m_Enumerations->find(target.m_Name);
                    k_Found != program.m_Enumerations->end())
                {
                    for (const auto& variant : k_Found->second->m_Variants)
                    {
                        if (variant.m_Inactive || HasThreadBail() || results.size() >= k_MaxExpansions)
                        {
                            continue;
                        }
                        for (const auto& field : variant.m_Fields)
                        {
                            const Type k_FieldType =
                                (!k_Found->second->m_Generics.empty() && target.m_Params && !target.m_Params->empty())
                                    ? SubstituteTypeParams(program, k_Found->second->m_Generics, *target.m_Params,
                                                           field.m_Type)
                                    : field.m_Type;
                            if (HasThreadBail())
                            {
                                break;
                            }
                            k_VisitField(k_FieldType);
                            if (HasThreadBail() || results.size() >= k_MaxExpansions)
                            {
                                break;
                            }
                        }
                    }
                }
            }
            else
            {
                if (const auto k_Found = program.m_Structures->find(target.m_Name);
                    k_Found != program.m_Structures->end())
                {
                    const std::string& siteModule = siteModuleOverride.empty() ? req.m_SiteModule : siteModuleOverride;
                    for (const auto& field : k_Found->second->m_Fields)
                    {
                        if (!MetaFieldVisible(*k_Found->second, field, siteModule))
                        {
                            continue;
                        }
                        const Type k_FieldType =
                            (!k_Found->second->m_Generics.empty() && target.m_Params && !target.m_Params->empty())
                                ? SubstituteTypeParams(program, k_Found->second->m_Generics, *target.m_Params,
                                                       field.m_Type)
                                : field.m_Type;
                        if (HasThreadBail())
                        {
                            break;
                        }
                        k_VisitField(k_FieldType);
                        if (HasThreadBail() || results.size() >= k_MaxExpansions)
                        {
                            break;
                        }
                    }
                }
            }
            loopParams.pop_back();
            loopValues.pop_back();
        }
    };
    k_Expand(k_Expand, baseArgs, 0);
    return results;
}

auto CheckDeferredAssertsForFn(Program& program, Lowering::IrTypes& assertTypes, const StaticAssertMap& assertsByFn,
                               const ConstForRequirements& reqsByFn, const Function& fn, const std::vector<Type>& args,
                               Source& source, Span span, const std::string& where, bool openArgs,
                               const std::string& siteModuleOverride = {}) -> SemaBailKind
{
    const auto k_Found = assertsByFn.find(&fn);
    if (k_Found == assertsByFn.end())
    {
        return SemaBailKind::None;
    }
    if (!openArgs)
    {
        for (const auto& arg : args)
        {
            if (TypeMentionsParameter(arg))
            {
                return SemaBailKind::None;
            }
        }
    }
    const auto k_FoundReqs = openArgs ? reqsByFn.end() : reqsByFn.find(&fn);
    for (const ProgramStaticAssertReq* req : k_Found->second)
    {
        const auto k_Hooks = ConstGenericsOf(program, assertTypes, req->m_SiteModule);
        if (!openArgs && k_FoundReqs != reqsByFn.end() && !k_FoundReqs->second.empty())
        {
            std::vector<GenericParam> extraParams;
            std::vector<Type> probeArgs;
            for (const auto& cfReq : k_FoundReqs->second)
            {
                const std::string& name = cfReq.m_Bound.m_Name;
                if (name.empty() || !ExprMentionsParamName(program, *req->m_Condition, name))
                {
                    continue;
                }
                bool seen = false;
                for (const auto& p : extraParams)
                {
                    if (p.m_Name == name)
                    {
                        seen = true;
                        break;
                    }
                }
                if (!seen)
                {
                    extraParams.push_back(cfReq.m_Bound);
                    Type probe{name};
                    probe.m_Form = Type::Form::Parameter;
                    probeArgs.push_back(std::move(probe));
                }
            }
            if (!probeArgs.empty())
            {
                const Bindings k_Bound(args.begin(), args.end());
                const auto k_Expanded =
                    ExpandConstForEdgeArgs(program, fn, probeArgs, k_Bound, reqsByFn, siteModuleOverride, false);
                if (HasThreadBail())
                {
                    return CurrentThreadBail();
                }
                const size_t k_Prefix = fn.m_Generics.size() < args.size() ? fn.m_Generics.size() : args.size();
                Function tempFn;
                tempFn.m_Name = fn.m_Name;
                tempFn.m_Generics.reserve(k_Prefix + extraParams.size());
                for (size_t i = 0; i < k_Prefix; ++i)
                {
                    tempFn.m_Generics.push_back(fn.m_Generics[i]);
                }
                tempFn.m_Generics.insert(tempFn.m_Generics.end(), extraParams.begin(), extraParams.end());
                for (const auto& expanded : k_Expanded)
                {
                    bool stillParam = false;
                    for (const auto& a : expanded)
                    {
                        if (TypeMentionsParameter(a))
                        {
                            stillParam = true;
                            break;
                        }
                    }
                    if (stillParam)
                    {
                        continue;
                    }
                    std::vector<Type> extArgs;
                    extArgs.reserve(k_Prefix + expanded.size());
                    for (size_t i = 0; i < k_Prefix; ++i)
                    {
                        extArgs.push_back(args[i]);
                    }
                    extArgs.insert(extArgs.end(), expanded.begin(), expanded.end());
                    const auto k_Outcome = ConstEval::ExpressionIn(
                        *req->m_Condition,
                        [&](const Expr& call)
                        {
                            return ConstCalleeOf(program, call, false);
                        },
                        k_Hooks, tempFn, extArgs);
                    if (!k_Outcome.m_Error.empty() || !k_Outcome.m_Value)
                    {
                        return FailStaticAssert(
                            source, span, where + ": static_assert condition is not a constant: " + req->m_Message,
                            tempFn, extArgs);
                    }
                    if (*k_Outcome.m_Value == 0)
                    {
                        return FailStaticAssert(source, span, where + ": static_assert failed: " + req->m_Message,
                                                tempFn, extArgs);
                    }
                }
                continue;
            }
        }
        const auto k_Outcome = ConstEval::ExpressionIn(
            *req->m_Condition,
            [&](const Expr& call)
            {
                return ConstCalleeOf(program, call, false);
            },
            k_Hooks, fn, args);
        if (openArgs && (!k_Outcome.m_Error.empty() || !k_Outcome.m_Value))
        {
            continue;
        }
        if (!k_Outcome.m_Error.empty() || !k_Outcome.m_Value)
        {
            return FailStaticAssert(source, span,
                                    where + ": static_assert condition is not a constant: " + req->m_Message, fn, args);
        }
        if (*k_Outcome.m_Value == 0)
        {
            return FailStaticAssert(source, span, where + ": static_assert failed: " + req->m_Message, fn, args);
        }
    }
    return SemaBailKind::None;
}

auto CheckConcreteStaticAsserts(
    Program& program, const StaticAssertMap& assertsByFn, const ConstForRequirements& reqsByFn,
    const GenericCallEdges& edgesByFn, const VerdictBypassContext* bypass,
    const std::function<void(const std::function<void(std::span<const ConcreteGenericCall>)>&)>& visit) -> SemaBailKind
{
    if (assertsByFn.empty())
    {
        return SemaBailKind::None;
    }
    // The generic fns whose instances reach a deferred assert through generic calls;
    // `visited` = the instances already checked (each once, at its first concrete call).
    // Both loops only build a set (a fixpoint), so their order cannot reach the output.
    std::unordered_set<const Function*> reachesAssert;
    // NOLINTNEXTLINE(bugprone-nondeterministic-pointer-iteration-order)
    for (const auto& [k_Fn, k_Unused] : assertsByFn)
    {
        reachesAssert.insert(k_Fn);
    }
    for (bool grew = true; grew;)
    {
        grew = false;
        // NOLINTNEXTLINE(bugprone-nondeterministic-pointer-iteration-order)
        for (const auto& [k_Caller, k_Edges] : edgesByFn)
        {
            if (reachesAssert.count(k_Caller) != 0)
            {
                continue;
            }
            for (const auto& edge : k_Edges)
            {
                if (reachesAssert.count(edge.m_Callee) != 0)
                {
                    reachesAssert.insert(k_Caller);
                    grew = true;
                    break;
                }
            }
        }
    }
    std::unordered_set<const Function*> reachesConstFor;
    if (bypass && !reqsByFn.empty())
    {
        // NOLINTNEXTLINE(bugprone-nondeterministic-pointer-iteration-order)
        for (const auto& [k_Fn, k_Unused] : reqsByFn)
        {
            reachesConstFor.insert(k_Fn);
        }
        for (bool grew = true; grew;)
        {
            grew = false;
            // NOLINTNEXTLINE(bugprone-nondeterministic-pointer-iteration-order)
            for (const auto& [k_Caller, k_Edges] : edgesByFn)
            {
                if (reachesConstFor.count(k_Caller) != 0)
                {
                    continue;
                }
                for (const auto& edge : k_Edges)
                {
                    if (reachesConstFor.count(edge.m_Callee) != 0)
                    {
                        reachesConstFor.insert(k_Caller);
                        grew = true;
                        break;
                    }
                }
            }
        }
    }
    Lowering::IrTypes assertTypes;
    std::set<std::pair<const Function*, std::string>> visited;
    SemaBailKind bail = SemaBailKind::None;
    visit(
        [&](std::span<const ConcreteGenericCall> calls)
        {
            if (bail != SemaBailKind::None)
            {
                return;
            }
            for (const auto& call : calls)
            {
                if (reachesAssert.count(call.m_Fn) == 0)
                {
                    continue;
                }
                if (bypass && reachesConstFor.count(call.m_Fn) == 0)
                {
                    if (bypass->CachedPass(*call.m_Fn, call.m_Args, edgesByFn))
                    {
                        ++program.m_InstanceVerdictCheckerHits;
                        continue;
                    }
                    if (!program.m_VerifiedInstanceVerdicts.empty())
                    {
                        ++program.m_InstanceVerdictCheckerMisses;
                    }
                }
                // UA2: through the generic calls the instance makes (`outer<U>` calling
                // `needs_open<U>`), each substituted, as instantiation would.
                std::vector<std::pair<const Function*, std::vector<Type>>> worklist{{call.m_Fn, call.m_Args}};
                const auto k_Outcome = RecoverNonThrowing(
                    *call.m_Unit->m_Source,
                    [&]() -> SemaBailKind
                    {
                        for (size_t pos = 0; pos < worklist.size(); ++pos)
                        {
                            const auto [k_Fn, k_CurArgs] = worklist[pos];
                            std::string argsKey;
                            for (const auto& a : k_CurArgs)
                            {
                                argsKey += DisplayType(a) + ',';
                            }
                            if (!visited.emplace(k_Fn, argsKey).second)
                            {
                                continue;
                            }
                            if (assertsByFn.find(k_Fn) != assertsByFn.end())
                            {
                                const std::string k_Where =
                                    "in call to '" + call.m_Fn->m_Name + "'" +
                                    (k_Fn == call.m_Fn ? std::string() : " (through '" + k_Fn->m_Name + "')");
                                if (const auto k_Bail = CheckDeferredAssertsForFn(
                                        program, assertTypes, assertsByFn, reqsByFn, *k_Fn, k_CurArgs,
                                        *call.m_Unit->m_Source, call.m_CallSpan, k_Where, false);
                                    k_Bail != SemaBailKind::None)
                                {
                                    return k_Bail;
                                }
                            }
                            const auto k_FoundEdges = edgesByFn.find(k_Fn);
                            if (k_FoundEdges == edgesByFn.end())
                            {
                                continue;
                            }
                            const std::vector<std::optional<Type>> k_Bound(k_CurArgs.begin(), k_CurArgs.end());
                            for (const auto& edge : k_FoundEdges->second)
                            {
                                if (reachesAssert.count(edge.m_Callee) == 0)
                                {
                                    continue;
                                }
                                for (auto& nextArgs :
                                     ExpandConstForEdgeArgs(program, *k_Fn, edge.m_Args, k_Bound, reqsByFn))
                                {
                                    worklist.emplace_back(edge.m_Callee, std::move(nextArgs));
                                }
                            }
                        }
                        return SemaBailKind::None;
                    });
                if (k_Outcome.m_Bail != SemaBailKind::None)
                {
                    bail = k_Outcome.m_Bail;
                    return;
                }
            }
        });
    return bail;
}

void SpecializeDualKindDefaults(const Program& program,
                                const std::vector<DefaultConformanceUse>& defaultConformanceUses,
                                const std::function<bool(const Unit*)>& retainChecks,
                                const std::shared_ptr<ProgramBodyChecks>& savedNonRoot, ConstForRequirements& reqsByFn,
                                GenericCallEdges& edgesByFn, StaticAssertMap& assertsByFn,
                                std::vector<std::unique_ptr<ProgramStaticAssertReq>>& specStaticAsserts,
                                std::vector<ProgramStaticAssertReq>& pendingSpecStaticAsserts)
{
    if (defaultConformanceUses.empty())
    {
        return;
    }
    const auto k_MatchesTargetKind = [](Stmt::ConstForInfo::Kind k, bool keepRecord)
    {
        const bool k_EnumKind = k == Stmt::ConstForInfo::Kind::Variants || k == Stmt::ConstForInfo::Kind::VariantFields;
        return keepRecord ? !k_EnumKind : k_EnumKind;
    };
    std::function<std::shared_ptr<MatchPattern>(const MatchPattern*)> clonePat =
        [&](const MatchPattern* src) -> std::shared_ptr<MatchPattern>
    {
        if (!src)
        {
            return nullptr;
        }
        auto out = std::make_shared<MatchPattern>();
        out->m_Kind = src->m_Kind;
        out->m_Span = src->m_Span;
        out->m_Name = src->m_Name;
        out->m_StructType = src->m_StructType;
        out->m_Entries.reserve(src->m_Entries.size());
        for (const auto& entry : src->m_Entries)
        {
            out->m_Entries.push_back(MatchPattern::Entry{entry.m_Key, entry.m_Span, clonePat(entry.m_Sub.get())});
        }
        out->m_BoolVal = src->m_BoolVal;
        out->m_Arity = src->m_Arity;
        out->m_Rest = src->m_Rest;
        return out;
    };
    std::function<E(const Expr&, bool)> cloneExpr = [&](const Expr& src, bool keepRecord) -> E
    {
        auto out = MakeExpr();
        out->m_Kind = src.m_Kind;
        out->m_Span = src.m_Span;
        out->m_Text = src.m_Text;
        out->m_Args.reserve(src.m_Args.size());
        for (const auto& a : src.m_Args)
        {
            out->m_Args.push_back(a ? cloneExpr(*a, keepRecord) : nullptr);
        }
        out->m_Arms.reserve(src.m_Arms.size());
        for (const auto& arm : src.m_Arms)
        {
            if (!arm)
            {
                out->m_Arms.emplace_back(nullptr);
                continue;
            }
            auto a = MakeMatchArm();
            a->m_Span = arm->m_Span;
            a->m_Variant = arm->m_Variant;
            a->m_Fields = arm->m_Fields;
            a->m_Bindings = arm->m_Bindings;
            a->m_FieldIndices = arm->m_FieldIndices;
            a->m_Symbols = arm->m_Symbols;
            a->m_Types = arm->m_Types;
            a->m_VariantIndex = arm->m_VariantIndex;
            a->m_Wildcard = arm->m_Wildcard;
            a->m_Terminates = arm->m_Terminates;
            a->m_Positional = arm->m_Positional;
            a->m_IsStructPattern = arm->m_IsStructPattern;
            a->m_OrGroup = arm->m_OrGroup;
            a->m_Alternatives.reserve(arm->m_Alternatives.size());
            for (const auto& alt : arm->m_Alternatives)
            {
                MatchArm::PatternAlternative copy;
                copy.m_Span = alt.m_Span;
                copy.m_Variant = alt.m_Variant;
                copy.m_Fields = alt.m_Fields;
                copy.m_Bindings = alt.m_Bindings;
                copy.m_Positional = alt.m_Positional;
                copy.m_PayloadPatterns.reserve(alt.m_PayloadPatterns.size());
                for (const auto& pp : alt.m_PayloadPatterns)
                {
                    copy.m_PayloadPatterns.push_back(clonePat(pp.get()));
                }
                a->m_Alternatives.push_back(std::move(copy));
            }
            a->m_Values.reserve(arm->m_Values.size());
            for (const auto& vp : arm->m_Values)
            {
                MatchValuePattern copy;
                copy.m_Low = vp.m_Low ? cloneExpr(*vp.m_Low, keepRecord) : nullptr;
                copy.m_High = vp.m_High ? cloneExpr(*vp.m_High, keepRecord) : nullptr;
                copy.m_Span = vp.m_Span;
                copy.m_Exclusive = vp.m_Exclusive;
                a->m_Values.push_back(std::move(copy));
            }
            a->m_Pattern = clonePat(arm->m_Pattern.get());
            a->m_PayloadPatterns.reserve(arm->m_PayloadPatterns.size());
            for (const auto& pp : arm->m_PayloadPatterns)
            {
                a->m_PayloadPatterns.push_back(clonePat(pp.get()));
            }
            a->m_FieldPaths = arm->m_FieldPaths;
            a->m_FieldTests = arm->m_FieldTests;
            a->m_DropPaths = arm->m_DropPaths;
            a->m_TargetConditions = arm->m_TargetConditions;
            a->m_Guard = arm->m_Guard ? cloneExpr(*arm->m_Guard, keepRecord) : nullptr;
            a->m_Expr = arm->m_Expr ? cloneExpr(*arm->m_Expr, keepRecord) : nullptr;
            out->m_Arms.push_back(std::move(a));
        }
        out->m_Count = src.m_Count;
        out->m_UpdateBase = src.m_UpdateBase ? cloneExpr(*src.m_UpdateBase, keepRecord) : nullptr;
        out->m_UpdateBaseSpan = src.m_UpdateBaseSpan;
        out->m_Type = src.m_Type;
        out->m_CastType = src.m_CastType;
        out->m_Constant = src.m_Constant;
        out->m_FloatingConstant = src.m_FloatingConstant;
        out->m_Symbol = src.m_Symbol;
        out->m_DynSlot = src.m_DynSlot;
        out->m_Parenthesized = src.m_Parenthesized;
        out->m_RawValueRead = src.m_RawValueRead;
        out->m_RangeIndex = src.m_RangeIndex;
        out->m_RestDefaults = src.m_RestDefaults;
        out->m_Literal = src.m_Literal;
        out->m_TypeArgsOnType = src.m_TypeArgsOnType;
        out->m_SelfSpelled = src.m_SelfSpelled;
        out->m_ParamsPack = src.m_ParamsPack;
        out->m_TreeDepth = src.m_TreeDepth;
        out->m_ModuleSegments = src.m_ModuleSegments;
        out->m_TypeArgs = src.m_TypeArgs;
        out->m_OwnerTypeArgs = src.m_OwnerTypeArgs;
        out->m_TypeLevelPath = src.m_TypeLevelPath;
        out->m_InstanceCall = src.m_InstanceCall;
        out->m_LinkName = src.m_LinkName;
        out->m_BoundInterface = src.m_BoundInterface;
        out->m_DynInterface = src.m_DynInterface;
        out->m_DynSlotCalls = src.m_DynSlotCalls;
        out->m_BoundArguments = src.m_BoundArguments;
        out->m_BorrowSource = src.m_BorrowSource;
        out->m_BorrowField = src.m_BorrowField;
        out->m_BorrowSourcesMore = src.m_BorrowSourcesMore;
        out->m_PackedAlign = src.m_PackedAlign;
        out->m_BitWidth = src.m_BitWidth;
        out->m_StoreInto = src.m_StoreInto;
        out->m_Wrap = src.m_Wrap;
        out->m_BorrowCarried = src.m_BorrowCarried;
        out->m_IsPlace = src.m_IsPlace;
        out->m_MutablePlace = src.m_MutablePlace;
        out->m_RedundantCast = src.m_RedundantCast;
        out->m_UnionMember = src.m_UnionMember;
        out->m_Terminates = src.m_Terminates;
        out->m_StatementMatch = src.m_StatementMatch;
        out->m_OperandsFirst = src.m_OperandsFirst;
        out->m_FreshLoan = src.m_FreshLoan;
        out->m_CarriedView = src.m_CarriedView;
        out->m_StoreResult = src.m_StoreResult;
        out->m_MovesOpaqueInputs = src.m_MovesOpaqueInputs;
        out->m_ScopedSpawn = src.m_ScopedSpawn;
        out->m_Interpolation = src.m_Interpolation;
        out->m_Prechecked = src.m_Prechecked;
        out->m_ResultConstructor = src.m_ResultConstructor;
        out->m_LayoutQuery = src.m_LayoutQuery;
        out->m_EmbedPending = src.m_EmbedPending;
        out->m_FieldNames = src.m_FieldNames;
        out->m_FieldIndices = src.m_FieldIndices;
        return out;
    };
    std::function<S(const Stmt&, bool)> cloneStmt = [&](const Stmt& src, bool keepRecord) -> S
    {
        auto out = MakeStmt();
        out->m_Kind = src.m_Kind;
        out->m_MutableBinding = src.m_MutableBinding;
        out->m_ValueFirst = src.m_ValueFirst;
        out->m_UnsafeBlock = src.m_UnsafeBlock;
        out->m_IfLetPattern = src.m_IfLetPattern;
        out->m_RangeFor = src.m_RangeFor;
        out->m_ForIn = src.m_ForIn;
        out->m_ForExclusive = src.m_ForExclusive;
        out->m_ForEnumerate = src.m_ForEnumerate;
        out->m_DestructurePart = src.m_DestructurePart;
        out->m_DestructureEnd = src.m_DestructureEnd;
        out->m_ConsumeSelf = src.m_ConsumeSelf;
        out->m_AsyncLet = src.m_AsyncLet;
        out->m_Symbol = src.m_Symbol;
        out->m_LoopDepth = src.m_LoopDepth;
        out->m_Span = src.m_Span;
        out->m_Name = src.m_Name;
        out->m_Op = src.m_Op;
        out->m_Label = src.m_Label;
        out->m_Destructure = src.m_Destructure;
        out->m_ConstFor = src.m_ConstFor;
        out->m_Annotation = src.m_Annotation;
        out->m_Type = src.m_Type;
        out->m_Expr = src.m_Expr ? cloneExpr(*src.m_Expr, keepRecord) : nullptr;
        out->m_Condition = src.m_Condition ? cloneExpr(*src.m_Condition, keepRecord) : nullptr;
        out->m_Place = src.m_Place ? cloneExpr(*src.m_Place, keepRecord) : nullptr;
        if (out->m_Expr && !src.m_Expr->m_Arms.empty())
        {
            for (size_t i = 0; i < src.m_Expr->m_Arms.size(); ++i)
            {
                if (src.m_Expr->m_Arms[i] && src.m_Expr->m_Arms[i]->m_Body && out->m_Expr->m_Arms[i])
                {
                    out->m_Expr->m_Arms[i]->m_Body = cloneStmt(*src.m_Expr->m_Arms[i]->m_Body, keepRecord);
                }
            }
        }
        out->m_Statements.reserve(src.m_Statements.size());
        for (const auto& sub : src.m_Statements)
        {
            if (!sub)
            {
                continue;
            }
            if (sub->m_Kind == Stmt::Kind::ConstFor && sub->m_ConstFor &&
                !k_MatchesTargetKind(sub->m_ConstFor->m_Kind, keepRecord))
            {
                continue;
            }
            out->m_Statements.push_back(cloneStmt(*sub, keepRecord));
        }
        const auto k_CloneSub = [&](const S& child) -> S
        {
            if (!child)
            {
                return nullptr;
            }
            if (child->m_Kind == Stmt::Kind::ConstFor && child->m_ConstFor &&
                !k_MatchesTargetKind(child->m_ConstFor->m_Kind, keepRecord))
            {
                auto empty = MakeStmt();
                empty->m_Kind = Stmt::Kind::Block;
                empty->m_Span = child->m_Span;
                empty->m_Type = Type{"void"};
                return empty;
            }
            return cloneStmt(*child, keepRecord);
        };
        out->m_Body = k_CloneSub(src.m_Body);
        out->m_Otherwise = k_CloneSub(src.m_Otherwise);
        out->m_Init = k_CloneSub(src.m_Init);
        out->m_Increment = k_CloneSub(src.m_Increment);
        return out;
    };
    // Fix MatchArm::body cloning for MatchPattern value lists and nested expressions if
    // MatchArm appears inside expr->arms of any statement's expr/condition/place:
    std::function<void(Expr&, const Expr&, bool)> fixMatchBodies = [&](Expr& dst, const Expr& src, bool keepRecord)
    {
        for (size_t i = 0; i < src.m_Args.size() && i < dst.m_Args.size(); ++i)
        {
            if (src.m_Args[i] && dst.m_Args[i])
            {
                fixMatchBodies(*dst.m_Args[i], *src.m_Args[i], keepRecord);
            }
        }
        if (src.m_UpdateBase && dst.m_UpdateBase)
        {
            fixMatchBodies(*dst.m_UpdateBase, *src.m_UpdateBase, keepRecord);
        }
        for (size_t i = 0; i < src.m_Arms.size() && i < dst.m_Arms.size(); ++i)
        {
            if (src.m_Arms[i] && dst.m_Arms[i])
            {
                if (src.m_Arms[i]->m_Guard && dst.m_Arms[i]->m_Guard)
                {
                    fixMatchBodies(*dst.m_Arms[i]->m_Guard, *src.m_Arms[i]->m_Guard, keepRecord);
                }
                if (src.m_Arms[i]->m_Expr && dst.m_Arms[i]->m_Expr)
                {
                    fixMatchBodies(*dst.m_Arms[i]->m_Expr, *src.m_Arms[i]->m_Expr, keepRecord);
                }
                if (src.m_Arms[i]->m_Body && !dst.m_Arms[i]->m_Body)
                {
                    dst.m_Arms[i]->m_Body = cloneStmt(*src.m_Arms[i]->m_Body, keepRecord);
                }
            }
        }
    };
    std::function<void(Stmt&, const Stmt&, bool)> fixStmtMatches = [&](Stmt& dst, const Stmt& src, bool keepRecord)
    {
        if (src.m_Expr && dst.m_Expr)
        {
            fixMatchBodies(*dst.m_Expr, *src.m_Expr, keepRecord);
        }
        if (src.m_Condition && dst.m_Condition)
        {
            fixMatchBodies(*dst.m_Condition, *src.m_Condition, keepRecord);
        }
        if (src.m_Place && dst.m_Place)
        {
            fixMatchBodies(*dst.m_Place, *src.m_Place, keepRecord);
        }
        size_t di = 0;
        for (const auto& sub : src.m_Statements)
        {
            if (!sub || (sub->m_Kind == Stmt::Kind::ConstFor && sub->m_ConstFor &&
                         !k_MatchesTargetKind(sub->m_ConstFor->m_Kind, keepRecord)))
            {
                continue;
            }
            if (di < dst.m_Statements.size() && dst.m_Statements[di])
            {
                fixStmtMatches(*dst.m_Statements[di], *sub, keepRecord);
            }
            ++di;
        }
        if (src.m_Body && dst.m_Body &&
            (src.m_Body->m_Kind != Stmt::Kind::ConstFor || !src.m_Body->m_ConstFor ||
             k_MatchesTargetKind(src.m_Body->m_ConstFor->m_Kind, keepRecord)))
        {
            fixStmtMatches(*dst.m_Body, *src.m_Body, keepRecord);
        }
        if (src.m_Otherwise && dst.m_Otherwise &&
            (src.m_Otherwise->m_Kind != Stmt::Kind::ConstFor || !src.m_Otherwise->m_ConstFor ||
             k_MatchesTargetKind(src.m_Otherwise->m_ConstFor->m_Kind, keepRecord)))
        {
            fixStmtMatches(*dst.m_Otherwise, *src.m_Otherwise, keepRecord);
        }
    };
    struct SpecKey
    {
        const Unit* m_Unit;
        const Function* m_Tmpl;
        bool m_KeepRecord;
        auto operator==(const SpecKey&) const -> bool = default;
    };
    struct SpecKeyHash
    {
        auto operator()(const SpecKey& k) const -> size_t
        {
            size_t h = std::hash<const void*>{}(k.m_Unit);
            h ^= std::hash<const void*>{}(k.m_Tmpl) + 0x9e3779b9 + (h << 6U) + (h >> 2U);
            return h ^ (k.m_KeepRecord ? 1u : 0u);
        }
    };
    std::unordered_map<SpecKey, Function*, SpecKeyHash> specialized;
    for (const auto& use : defaultConformanceUses)
    {
        if (!use.m_Synthesized || !use.m_Unit)
        {
            continue;
        }
        const Function* tmpl = use.m_DefaultTemplate;
        if (tmpl && tmpl->m_Body && tmpl->m_DefaultNeedsRecord && tmpl->m_DefaultNeedsEnum)
        {
            const bool k_Rec = IsMetaRecord(program, use.m_Target);
            const bool k_En = IsMetaEnum(program, use.m_Target);
            if (k_Rec || k_En)
            {
                const bool k_KeepRecord = k_Rec;
                auto& specSlot = specialized[{use.m_Unit, tmpl, k_KeepRecord}];
                if (!specSlot)
                {
                    const AstArenaScope k_ArenaScope(EnsureArena(use.m_Unit->m_Module).get());
                    auto spec = std::make_unique<Function>();
                    spec->m_Name = tmpl->m_Name + (k_KeepRecord ? "$rec" : "$enum");
                    spec->m_LinkName = "agni_fn_" + use.m_Unit->m_Module.m_Name + "$$spec$" +
                                       (use.m_Interface ? use.m_Interface->m_ModuleName : std::string{}) + '$' +
                                       (use.m_Interface ? use.m_Interface->m_Name : std::string{}) + '.' +
                                       use.m_Method + (k_KeepRecord ? "$rec" : "$enum");
                    spec->m_PublicSymbol = true;
                    spec->m_UnsafeFunction = tmpl->m_UnsafeFunction;
                    spec->m_Receiver = tmpl->m_Receiver;
                    spec->m_WrittenReceiverMode = tmpl->m_WrittenReceiverMode;
                    spec->m_AssociatedSyntax = tmpl->m_AssociatedSyntax;
                    spec->m_ExpressionBody = tmpl->m_ExpressionBody;
                    spec->m_DefaultNeedsRecord = k_KeepRecord;
                    spec->m_DefaultNeedsEnum = !k_KeepRecord;
                    spec->m_Generics = tmpl->m_Generics;
                    spec->m_Parameters = tmpl->m_Parameters;
                    spec->m_Result = tmpl->m_Result;
                    spec->m_NeverResult = tmpl->m_NeverResult;
                    spec->m_BorrowFrom = tmpl->m_BorrowFrom;
                    spec->m_BorrowFromMore = tmpl->m_BorrowFromMore;
                    spec->m_BorrowFromFields = tmpl->m_BorrowFromFields;
                    spec->m_BorrowSource = tmpl->m_BorrowSource;
                    spec->m_BorrowSourcesMore = tmpl->m_BorrowSourcesMore;
                    spec->m_BorrowField = tmpl->m_BorrowField;
                    spec->m_BorrowCarried = tmpl->m_BorrowCarried;
                    spec->m_StoreInto = tmpl->m_StoreInto;
                    spec->m_Body = cloneStmt(*tmpl->m_Body, k_KeepRecord);
                    fixStmtMatches(*spec->m_Body, *tmpl->m_Body, k_KeepRecord);
                    spec->m_Span = {};
                    spec->m_Body->m_Span = {};
                    specSlot = spec.get();
                    use.m_Unit->m_Module.m_SynthesizedMethods.push_back(std::move(spec));
                    const bool k_SaveNr = retainChecks(use.m_Unit);
                    if (const auto k_It = reqsByFn.find(tmpl); k_It != reqsByFn.end())
                    {
                        const auto k_OrigReqs = k_It->second;
                        for (const auto& req : k_OrigReqs)
                        {
                            if (req.m_Target.m_Form == Type::Form::Parameter && req.m_Target.m_Name == "Self" &&
                                req.m_IsEnum != !k_KeepRecord)
                            {
                                continue;
                            }
                            ProgramConstForReq sreq = req;
                            sreq.m_Fn = specSlot;
                            if (req.m_Target.m_Form == Type::Form::Parameter && req.m_Target.m_Name == "Self")
                            {
                                sreq.m_SiteModule = use.m_Unit->m_Module.m_Name;
                            }
                            reqsByFn[specSlot].push_back(sreq);
                            if (k_SaveNr)
                            {
                                savedNonRoot->m_ConstForReqs.push_back(std::move(sreq));
                            }
                        }
                    }
                    if (const auto k_It = edgesByFn.find(tmpl); k_It != edgesByFn.end())
                    {
                        const auto k_OrigEdges = k_It->second;
                        for (const auto& edge : k_OrigEdges)
                        {
                            ProgramGenericCallEdge sedge = edge;
                            sedge.m_Caller = specSlot;
                            edgesByFn[specSlot].push_back(sedge);
                            if (k_SaveNr)
                            {
                                savedNonRoot->m_GenericEdges.push_back(std::move(sedge));
                            }
                        }
                    }
                    if (const auto k_It = assertsByFn.find(tmpl); k_It != assertsByFn.end())
                    {
                        const auto k_OrigAsserts = k_It->second;
                        for (const ProgramStaticAssertReq* sa : k_OrigAsserts)
                        {
                            ProgramStaticAssertReq ssa = *sa;
                            ssa.m_Fn = specSlot;
                            specStaticAsserts.push_back(std::make_unique<ProgramStaticAssertReq>(ssa));
                            assertsByFn[specSlot].push_back(specStaticAsserts.back().get());
                            if (k_SaveNr)
                            {
                                pendingSpecStaticAsserts.push_back(std::move(ssa));
                            }
                        }
                    }
                }
                if (use.m_Synthesized->m_Body && !use.m_Synthesized->m_Body->m_Statements.empty() &&
                    use.m_Synthesized->m_Body->m_Statements[0]->m_Expr)
                {
                    auto& top = use.m_Synthesized->m_Body->m_Statements[0]->m_Expr;
                    Expr& call = top->m_Kind == Expr::Kind::Await && !top->m_Args.empty() ? *top->m_Args[0] : *top;
                    call.m_Text = specSlot->m_Name;
                    if (call.m_InstanceCall)
                    {
                        auto nextIc = std::make_shared<InstanceCall>(*call.m_InstanceCall);
                        nextIc->m_Generic = specSlot;
                        if (!TypeMentionsParameter(use.m_Target))
                        {
                            call.m_LinkName = InstanceLinkName(specSlot->m_LinkName, nextIc->m_Args);
                        }
                        call.m_InstanceCall = std::move(nextIc);
                    }
                    if (top->m_Kind == Expr::Kind::Await && specSlot->m_AsyncPoll && top->m_InstanceCall)
                    {
                        auto pollIc = std::make_shared<InstanceCall>(*top->m_InstanceCall);
                        pollIc->m_Generic = specSlot->m_AsyncPoll;
                        if (!TypeMentionsParameter(use.m_Target))
                        {
                            top->m_LinkName = InstanceLinkName(specSlot->m_AsyncPoll->m_LinkName, pollIc->m_Args);
                        }
                        top->m_InstanceCall = std::move(pollIc);
                    }
                }
            }
        }
        if (!use.m_Synthesized->m_Generics.empty() && use.m_Synthesized->m_Body &&
            !use.m_Synthesized->m_Body->m_Statements.empty() && use.m_Synthesized->m_Body->m_Statements[0]->m_Expr)
        {
            const auto& top = use.m_Synthesized->m_Body->m_Statements[0]->m_Expr;
            const Expr& call = top->m_Kind == Expr::Kind::Await && !top->m_Args.empty() ? *top->m_Args[0] : *top;
            if (call.m_InstanceCall && call.m_InstanceCall->m_Generic)
            {
                ProgramGenericCallEdge edge{use.m_Synthesized, call.m_InstanceCall->m_Generic,
                                            call.m_InstanceCall->m_Args};
                edgesByFn[use.m_Synthesized].push_back(edge);
                if (retainChecks(use.m_Unit))
                {
                    savedNonRoot->m_GenericEdges.push_back(std::move(edge));
                }
            }
        }
    }
}

auto CheckDefaultConformanceUses(Program& program, const std::vector<DefaultConformanceUse>& defaultConformanceUses,
                                 std::span<const DeferredUnitChecks> unitChecks, const ConstForRequirements& reqsByFn,
                                 const GenericCallEdges& edgesByFn, const StaticAssertMap& assertsByFn) -> SemaBailKind
{
    if (defaultConformanceUses.empty())
    {
        return SemaBailKind::None;
    }
    Lowering::IrTypes assertTypes;
    auto exprMentionsParam = [](const auto& selfT, const Type& t, std::string_view pname) -> bool
    {
        if (t.m_Form == Type::Form::Parameter && t.m_Name == pname)
        {
            return true;
        }
        if ((t.m_Element && selfT(selfT, *t.m_Element, pname)) || (t.m_Error && selfT(selfT, *t.m_Error, pname)))
        {
            return true;
        }
        if (t.m_Args)
        {
            for (const auto& a : *t.m_Args)
            {
                if (selfT(selfT, a.m_Type, pname))
                {
                    return true;
                }
            }
        }
        if (t.m_Params)
        {
            for (const auto& p : *t.m_Params)
            {
                if (selfT(selfT, p, pname))
                {
                    return true;
                }
            }
        }
        return false;
    };
    std::set<std::pair<const Function*, std::string>> recordedSelfHits;
    for (const auto& entry : unitChecks)
    {
        for (const auto& hit : entry.m_DefaultSelfHits)
        {
            recordedSelfHits.insert(hit);
        }
    }
    std::unordered_map<std::string_view, const Function*> fnByLinkName;
    bool fnByLinkNameBuilt = false;
    auto findFnByLink = [&](std::string_view link) -> const Function*
    {
        if (link.empty())
        {
            return nullptr;
        }
        if (!fnByLinkNameBuilt)
        {
            fnByLinkNameBuilt = true;
            for (const auto& uptr : program.m_Units)
            {
                if (!uptr)
                {
                    continue;
                }
                for (const auto& f : uptr->m_Module.m_Functions)
                {
                    if (!f.m_LinkName.empty())
                    {
                        fnByLinkName.emplace(f.m_LinkName, &f);
                    }
                }
                for (const auto& f : uptr->m_Module.m_SynthesizedMethods)
                {
                    if (f && !f->m_LinkName.empty())
                    {
                        fnByLinkName.emplace(f->m_LinkName, f.get());
                    }
                }
            }
        }
        const auto k_It = fnByLinkName.find(link);
        return k_It == fnByLinkName.end() ? nullptr : k_It->second;
    };
    auto defaultParamEquatesSelf = [&](const Function& tmpl, std::string_view pname) -> bool
    {
        if (recordedSelfHits.contains({&tmpl, std::string(pname)}))
        {
            return true;
        }
        if (!tmpl.m_Body)
        {
            return false;
        }
        auto isPurePname = [&](const Type& t)
        {
            return exprMentionsParam(exprMentionsParam, t, pname) && !exprMentionsParam(exprMentionsParam, t, "Self");
        };
        auto isSelfType = [&](const Type& t)
        {
            return exprMentionsParam(exprMentionsParam, t, "Self");
        };
        auto typesEquate = [&](const Type& a, const Type& b)
        {
            return (isSelfType(a) && isPurePname(b)) || (isPurePname(a) && isSelfType(b));
        };
        bool found = false;
        std::function<void(const Expr&)> visitEx = [&](const Expr& e)
        {
            if (found)
            {
                return;
            }
            if ((e.m_Kind == Expr::Kind::Call || e.m_Kind == Expr::Kind::MethodCall) && e.m_InstanceCall &&
                e.m_InstanceCall->m_Generic)
            {
                const Function& callee = *e.m_InstanceCall->m_Generic;
                const size_t k_Offset =
                    (e.m_Kind == Expr::Kind::MethodCall && e.m_Args.size() == callee.m_Parameters.size() + 1) ? 1 : 0;
                for (size_t i = 0; i + k_Offset < e.m_Args.size() && i < callee.m_Parameters.size(); ++i)
                {
                    if (!e.m_Args[i + k_Offset])
                    {
                        continue;
                    }
                    if (isPurePname(e.m_Args[i + k_Offset]->m_Type))
                    {
                        const Type k_Expected = SubstituteGeneric(program, callee, callee.m_Parameters[i].m_Type,
                                                                  [&]
                                                                  {
                                                                      std::vector<std::optional<Type>> b;
                                                                      b.reserve(e.m_InstanceCall->m_Args.size());
                                                                      for (const auto& a : e.m_InstanceCall->m_Args)
                                                                      {
                                                                          b.emplace_back(a);
                                                                      }
                                                                      return b;
                                                                  }());
                        if (isSelfType(k_Expected))
                        {
                            found = true;
                            return;
                        }
                    }
                }
            }
            else if (e.m_Kind == Expr::Kind::Call || e.m_Kind == Expr::Kind::MethodCall)
            {
                if (const Function* callee = findFnByLink(e.m_LinkName.Str()))
                {
                    const size_t k_Offset =
                        (e.m_Kind == Expr::Kind::MethodCall && e.m_Args.size() == callee->m_Parameters.size() + 1) ? 1
                                                                                                                   : 0;
                    for (size_t i = 0; i + k_Offset < e.m_Args.size() && i < callee->m_Parameters.size(); ++i)
                    {
                        if (e.m_Args[i + k_Offset] &&
                            typesEquate(e.m_Args[i + k_Offset]->m_Type, callee->m_Parameters[i].m_Type))
                        {
                            found = true;
                            return;
                        }
                    }
                }
            }
            if (e.m_Kind == Expr::Kind::Binary && e.m_Args.size() == 2 && e.m_Args[0] && e.m_Args[1] &&
                typesEquate(e.m_Args[0]->m_Type, e.m_Args[1]->m_Type))
            {
                found = true;
                return;
            }
            if (e.m_Kind == Expr::Kind::ArrayLiteral || e.m_Kind == Expr::Kind::ArrayRepeat)
            {
                const Type k_Elem = e.m_Type.m_Element ? *e.m_Type.m_Element : e.m_Type;
                for (const auto& a : e.m_Args)
                {
                    if (a && typesEquate(k_Elem, a->m_Type))
                    {
                        found = true;
                        return;
                    }
                }
            }
            if (e.m_Kind == Expr::Kind::Match)
            {
                for (const auto& arm : e.m_Arms)
                {
                    if (arm && arm->m_Expr && typesEquate(e.m_Type, arm->m_Expr->m_Type))
                    {
                        found = true;
                        return;
                    }
                }
            }
            for (const auto& a : e.m_Args)
            {
                if (a)
                {
                    visitEx(*a);
                }
            }
            if (e.m_UpdateBase)
            {
                visitEx(*e.m_UpdateBase);
            }
            for (const auto& arm : e.m_Arms)
            {
                if (arm && arm->m_Guard)
                {
                    visitEx(*arm->m_Guard);
                }
                if (arm && arm->m_Expr)
                {
                    visitEx(*arm->m_Expr);
                }
            }
        };
        std::function<void(const Stmt&)> visitSt = [&](const Stmt& st)
        {
            if (found)
            {
                return;
            }
            if (st.m_Kind == Stmt::Kind::Binding && st.m_Expr && typesEquate(st.m_Type, st.m_Expr->m_Type))
            {
                found = true;
                return;
            }
            if (st.m_Kind == Stmt::Kind::Assign && st.m_Place && st.m_Expr &&
                typesEquate(st.m_Place->m_Type, st.m_Expr->m_Type))
            {
                found = true;
                return;
            }
            if (st.m_Kind == Stmt::Kind::Return && st.m_Expr && typesEquate(tmpl.m_Result, st.m_Expr->m_Type))
            {
                found = true;
                return;
            }
            for (const E* ep : {&st.m_Expr, &st.m_Condition, &st.m_Place})
            {
                if (*ep)
                {
                    visitEx(**ep);
                }
            }
            if (st.m_Expr)
            {
                for (const auto& arm : st.m_Expr->m_Arms)
                {
                    if (arm && arm->m_Body)
                    {
                        visitSt(*arm->m_Body);
                    }
                }
            }
            for (const auto& sub : st.m_Statements)
            {
                if (sub)
                {
                    visitSt(*sub);
                }
            }
            for (const S* sp : {&st.m_Body, &st.m_Otherwise, &st.m_Init, &st.m_Increment})
            {
                if (*sp)
                {
                    visitSt(**sp);
                }
            }
        };
        visitSt(*tmpl.m_Body);
        return found;
    };
    for (const auto& use : defaultConformanceUses)
    {
        if (use.m_Interface && use.m_DefaultTemplate)
        {
            bool failedRhsSelf = false;
            const auto k_Outcome = RecoverNonThrowing(
                *use.m_Unit->m_Source,
                [&]() -> SemaBailKind
                {
                    for (size_t k = 0; k < use.m_Interface->m_Generics.size() && k < use.m_InterfaceArgs.size(); ++k)
                    {
                        const auto& gp = use.m_Interface->m_Generics[k];
                        if (gp.m_DefaultType && gp.m_DefaultType->m_Name == "Self" &&
                            use.m_InterfaceArgs[k] != use.m_Target &&
                            defaultParamEquatesSelf(*use.m_DefaultTemplate, gp.m_Name))
                        {
                            failedRhsSelf = true;
                            return FailNonThrowing(*use.m_Unit->m_Source, "E0413",
                                                   DisplayType(use.m_Target) + " impl " + use.m_Interface->m_Name +
                                                       "<" + DisplayType(use.m_InterfaceArgs[k]) +
                                                       "> cannot inherit default '" + use.m_Method + "' (requires " +
                                                       gp.m_Name + " == Self); define `fn " +
                                                       DisplayType(use.m_Target) + '.' + use.m_Method + "` explicitly",
                                                   use.m_Span);
                        }
                    }
                    return SemaBailKind::None;
                });
            if (k_Outcome.m_Bail != SemaBailKind::None)
            {
                return k_Outcome.m_Bail;
            }
            if (failedRhsSelf)
            {
                continue;
            }
        }
        if (TypeMentionsParameter(use.m_Target))
        {
            // UA2: `Wrap<T> impl Decode` with a hidden field fails for every T.
            std::vector<Type> openArgs{use.m_Target};
            openArgs.insert(openArgs.end(), use.m_InterfaceArgs.begin(), use.m_InterfaceArgs.end());
            const auto k_Outcome = RecoverNonThrowing(
                *use.m_Unit->m_Source,
                [&]() -> SemaBailKind
                {
                    return CheckDeferredAssertsForFn(
                        program, assertTypes, assertsByFn, reqsByFn, *use.m_DefaultTemplate, openArgs,
                        *use.m_Unit->m_Source, use.m_Span,
                        "in conformance " + DisplayType(use.m_Target) + " impl " + use.m_Interface->m_Name, true);
                });
            if (k_Outcome.m_Bail != SemaBailKind::None)
            {
                return k_Outcome.m_Bail;
            }
            continue;
        }
        std::vector<Type> startArgs;
        startArgs.reserve(1 + use.m_InterfaceArgs.size());
        startArgs.push_back(use.m_Target);
        for (const auto& a : use.m_InterfaceArgs)
        {
            startArgs.push_back(a);
        }
        std::vector<std::pair<const Function*, std::vector<Type>>> worklist{
            {use.m_DefaultTemplate, std::move(startArgs)}};
        std::set<std::pair<const Function*, std::string>> visited;
        const auto k_Outcome = RecoverNonThrowing(
            *use.m_Unit->m_Source,
            [&]() -> SemaBailKind
            {
                for (size_t pos = 0; pos < worklist.size(); ++pos)
                {
                    const auto [k_Fn, k_CurArgs] = worklist[pos];
                    std::string argsKey;
                    for (const auto& a : k_CurArgs)
                    {
                        argsKey += DisplayType(a) + ',';
                    }
                    if (!visited.emplace(k_Fn, argsKey).second)
                    {
                        continue;
                    }
                    const bool k_BothKinds = k_Fn->m_DefaultNeedsRecord && k_Fn->m_DefaultNeedsEnum;
                    if (k_BothKinds)
                    {
                        if (!k_CurArgs.empty() && !IsMetaRecord(program, k_CurArgs[0]) &&
                            !IsMetaEnum(program, k_CurArgs[0]) && !TypeMentionsParameter(k_CurArgs[0]))
                        {
                            return FailNonThrowing(*use.m_Unit->m_Source, "E0102",
                                                   "in conformance " + DisplayType(use.m_Target) + " impl " +
                                                       use.m_Interface->m_Name + ": type " + DisplayType(k_CurArgs[0]) +
                                                       " does not implement meta::Record or meta::Enum (expected "
                                                       "a `struct`, `c struct`, or `enum`)",
                                                   use.m_Span);
                        }
                    }
                    else
                    {
                        if (k_Fn->m_DefaultNeedsRecord && !k_CurArgs.empty() && !TypeMentionsParameter(k_CurArgs[0]) &&
                            !IsMetaRecord(program, k_CurArgs[0]))
                        {
                            return FailNonThrowing(*use.m_Unit->m_Source, "E0102",
                                                   "in conformance " + DisplayType(use.m_Target) + " impl " +
                                                       use.m_Interface->m_Name + ": type " + DisplayType(k_CurArgs[0]) +
                                                       " does not implement meta::Record "
                                                       "(expected a `struct` or `c struct`)",
                                                   use.m_Span);
                        }
                        if (k_Fn->m_DefaultNeedsEnum && !k_CurArgs.empty() && !TypeMentionsParameter(k_CurArgs[0]) &&
                            !IsMetaEnum(program, k_CurArgs[0]))
                        {
                            return FailNonThrowing(*use.m_Unit->m_Source, "E0102",
                                                   "in conformance " + DisplayType(use.m_Target) + " impl " +
                                                       use.m_Interface->m_Name + ": type " + DisplayType(k_CurArgs[0]) +
                                                       " does not implement meta::Enum "
                                                       "(expected an `enum`)",
                                                   use.m_Span);
                        }
                    }
                    std::vector<std::optional<Type>> bound;
                    bound.reserve(k_CurArgs.size());
                    for (const auto& a : k_CurArgs)
                    {
                        bound.emplace_back(a);
                    }
                    if (const auto k_FoundReqs = reqsByFn.find(k_Fn); k_FoundReqs != reqsByFn.end())
                    {
                        for (const auto& req : k_FoundReqs->second)
                        {
                            const Type k_SubTarget = SubstituteGeneric(program, *k_Fn, req.m_Target, bound);
                            if (TypeMentionsParameter(k_SubTarget))
                            {
                                continue;
                            }
                            if (k_BothKinds && k_Fn == use.m_DefaultTemplate &&
                                req.m_Target.m_Form == Type::Form::Parameter && req.m_Target.m_Name == "Self")
                            {
                                if (req.m_IsEnum && IsMetaRecord(program, k_SubTarget))
                                {
                                    continue;
                                }
                                if (!req.m_IsEnum && IsMetaEnum(program, k_SubTarget))
                                {
                                    continue;
                                }
                            }
                            if (req.m_IsEnum)
                            {
                                if (!IsMetaEnum(program, k_SubTarget))
                                {
                                    return FailNonThrowing(*use.m_Unit->m_Source, "E0102",
                                                           "in conformance " + DisplayType(use.m_Target) + " impl " +
                                                               use.m_Interface->m_Name + ": type " +
                                                               DisplayType(k_SubTarget) +
                                                               " does not implement meta::Enum (expected an "
                                                               "`enum`)",
                                                           use.m_Span);
                                }
                                CheckConstForTarget(program, req, k_SubTarget, *use.m_Unit->m_Source, use.m_Span,
                                                    [&]
                                                    {
                                                        return "in conformance " + DisplayType(use.m_Target) +
                                                               " impl " + use.m_Interface->m_Name;
                                                    });
                                continue;
                            }
                            if (!IsMetaRecord(program, k_SubTarget))
                            {
                                return FailNonThrowing(*use.m_Unit->m_Source, "E0102",
                                                       "in conformance " + DisplayType(use.m_Target) + " impl " +
                                                           use.m_Interface->m_Name + ": type " +
                                                           DisplayType(k_SubTarget) +
                                                           " does not implement meta::Record (expected a "
                                                           "`struct` or `c struct`)",
                                                       use.m_Span);
                            }
                            const std::string& siteMod = (k_Fn->m_DefaultBodyTemplate && k_BothKinds && use.m_Unit)
                                                             ? use.m_Unit->m_Module.m_Name
                                                             : req.m_SiteModule;
                            CheckConstForTarget(
                                program, req, k_SubTarget, *use.m_Unit->m_Source, use.m_Span,
                                [&]
                                {
                                    return "in conformance " + DisplayType(use.m_Target) + " impl " +
                                           use.m_Interface->m_Name;
                                },
                                siteMod);
                        }
                    }
                    const std::string k_SiteMod = (k_Fn->m_DefaultBodyTemplate && k_BothKinds && use.m_Unit)
                                                      ? use.m_Unit->m_Module.m_Name
                                                      : std::string{};
                    if (const auto k_Bail = CheckDeferredAssertsForFn(
                            program, assertTypes, assertsByFn, reqsByFn, *k_Fn, k_CurArgs, *use.m_Unit->m_Source,
                            use.m_Span,
                            "in conformance " + DisplayType(use.m_Target) + " impl " + use.m_Interface->m_Name, false,
                            k_SiteMod);
                        k_Bail != SemaBailKind::None)
                    {
                        return k_Bail;
                    }
                    if (const auto k_FoundEdges = edgesByFn.find(k_Fn); k_FoundEdges != edgesByFn.end())
                    {
                        for (const auto& edge : k_FoundEdges->second)
                        {
                            for (auto& nextArgs :
                                 ExpandConstForEdgeArgs(program, *k_Fn, edge.m_Args, bound, reqsByFn, k_SiteMod))
                            {
                                for (size_t k = 0; k < nextArgs.size() && k < edge.m_Callee->m_Generics.size(); ++k)
                                {
                                    if (edge.m_Callee->m_Generics[k].m_RecordBound &&
                                        !TypeMentionsParameter(nextArgs[k]) && !IsMetaRecord(program, nextArgs[k]))
                                    {
                                        return FailNonThrowing(*use.m_Unit->m_Source, "E0102",
                                                               "in conformance " + DisplayType(use.m_Target) +
                                                                   " impl " + use.m_Interface->m_Name + ": type " +
                                                                   DisplayType(nextArgs[k]) +
                                                                   " does not implement meta::Record (expected a "
                                                                   "`struct` or `c struct`)",
                                                               use.m_Span);
                                    }
                                    if (edge.m_Callee->m_Generics[k].m_EnumBound &&
                                        !TypeMentionsParameter(nextArgs[k]) && !IsMetaEnum(program, nextArgs[k]))
                                    {
                                        return FailNonThrowing(*use.m_Unit->m_Source, "E0102",
                                                               "in conformance " + DisplayType(use.m_Target) +
                                                                   " impl " + use.m_Interface->m_Name + ": type " +
                                                                   DisplayType(nextArgs[k]) +
                                                                   " does not implement meta::Enum (expected an "
                                                                   "`enum`)",
                                                               use.m_Span);
                                    }
                                }
                                worklist.emplace_back(edge.m_Callee, std::move(nextArgs));
                            }
                        }
                    }
                }
                return SemaBailKind::None;
            });
        if (k_Outcome.m_Bail != SemaBailKind::None)
        {
            return k_Outcome.m_Bail;
        }
    }
    return SemaBailKind::None;
}

auto CheckGenericCExports(Program& program, const PhaseUnits& units, std::span<const DeferredUnitChecks> unitChecks,
                          const GenericCallEdges& edgesByFn) -> SemaBailKind
{
    // L7.9 Part 2: validate concrete instantiations of generic `export C fn`s and reject
    // uninstantiated ones cleanly with E0609.
    std::unordered_set<const Function*> genericCExports;
    for (const size_t k_Index : units.DependencyOrder())
    {
        for (const auto& f : program.m_Units[k_Index]->m_Module.m_Functions)
        {
            if (f.m_CAbi == Function::CAbi::Export && !f.m_Generics.empty() && !f.m_Poisoned)
            {
                genericCExports.insert(&f);
            }
        }
    }
    if (genericCExports.empty())
    {
        return SemaBailKind::None;
    }
    std::unordered_set<const Function*> reachesCExport = genericCExports;
    for (bool grew = true; grew;)
    {
        grew = false;
        // NOLINTNEXTLINE(bugprone-nondeterministic-pointer-iteration-order)
        for (const auto& [k_Caller, k_Edges] : edgesByFn)
        {
            if (reachesCExport.contains(k_Caller))
            {
                continue;
            }
            for (const auto& edge : k_Edges)
            {
                if (reachesCExport.contains(edge.m_Callee))
                {
                    reachesCExport.insert(k_Caller);
                    grew = true;
                    break;
                }
            }
        }
    }
    std::unordered_set<const Function*> seenCExports;
    for (const auto& entry : unitChecks)
    {
        for (const auto& call : entry.m_ConcreteCalls)
        {
            if (!reachesCExport.contains(call.m_Fn))
            {
                continue;
            }
            const auto k_Outcome = RecoverNonThrowing(
                *call.m_Unit->m_Source,
                [&]() -> SemaBailKind
                {
                    std::vector<std::pair<const Function*, std::vector<Type>>> worklist{{call.m_Fn, call.m_Args}};
                    std::set<std::pair<const Function*, std::string>> visited;
                    for (size_t pos = 0; pos < worklist.size(); ++pos)
                    {
                        const auto [k_Fn, k_CurArgs] = worklist[pos];
                        std::string argsKey;
                        for (const auto& a : k_CurArgs)
                        {
                            argsKey += DisplayType(a) + ',';
                        }
                        if (!visited.emplace(k_Fn, argsKey).second)
                        {
                            continue;
                        }
                        std::vector<std::optional<Type>> bound;
                        bound.reserve(k_CurArgs.size());
                        for (const auto& a : k_CurArgs)
                        {
                            bound.emplace_back(a);
                        }
                        if (genericCExports.contains(k_Fn))
                        {
                            seenCExports.insert(k_Fn);
                            bool allConcrete = true;
                            for (const auto& p : k_Fn->m_Parameters)
                            {
                                const Type k_Sub = SubstituteGeneric(program, *k_Fn, p.m_Type, bound);
                                if (TypeMentionsParameter(k_Sub))
                                {
                                    allConcrete = false;
                                }
                                else if (const auto k_Bail = CheckCSignatureType(program, *call.m_Unit, k_Fn->m_Abi,
                                                                                 k_Sub, k_Sub, call.m_CallSpan, false);
                                         k_Bail != SemaBailKind::None)
                                {
                                    return k_Bail;
                                }
                            }
                            const Type k_SubRes = SubstituteGeneric(program, *k_Fn, k_Fn->m_Result, bound);
                            if (TypeMentionsParameter(k_SubRes))
                            {
                                allConcrete = false;
                            }
                            else if (const auto k_Bail = CheckCSignatureType(program, *call.m_Unit, k_Fn->m_Abi,
                                                                             k_SubRes, k_SubRes, call.m_CallSpan, true);
                                     k_Bail != SemaBailKind::None)
                            {
                                return k_Bail;
                            }
                            if (allConcrete)
                            {
                                if (const auto k_Bail = CheckCallingConventionNonThrowing(
                                        program, *call.m_Unit->m_Source, k_Fn->m_Abi, call.m_CallSpan);
                                    k_Bail != SemaBailKind::None)
                                {
                                    return k_Bail;
                                }
                            }
                        }
                        if (const auto k_FoundEdges = edgesByFn.find(k_Fn); k_FoundEdges != edgesByFn.end())
                        {
                            for (const auto& edge : k_FoundEdges->second)
                            {
                                if (!reachesCExport.contains(edge.m_Callee))
                                {
                                    continue;
                                }
                                std::vector<Type> nextArgs;
                                nextArgs.reserve(edge.m_Args.size());
                                for (const auto& a : edge.m_Args)
                                {
                                    nextArgs.push_back(SubstituteGeneric(program, *k_Fn, a, bound));
                                }
                                worklist.emplace_back(edge.m_Callee, std::move(nextArgs));
                            }
                        }
                    }
                    return SemaBailKind::None;
                });
            if (k_Outcome.m_Bail != SemaBailKind::None)
            {
                return k_Outcome.m_Bail;
            }
        }
    }
    for (const auto& entry : unitChecks)
    {
        if (!entry.m_Unit)
        {
            continue;
        }
        auto& unit = *entry.m_Unit;
        for (const auto& f : unit.m_Module.m_Functions)
        {
            if (genericCExports.contains(&f) && !seenCExports.contains(&f))
            {
                const auto k_Outcome = RecoverNonThrowing(
                    *unit.m_Source,
                    [&]() -> SemaBailKind
                    {
                        return FailNonThrowing(*unit.m_Source, "E0609",
                                               "uninstantiated generic `export C fn` '" + f.m_Name +
                                                   "' cannot be exported; call or take a specialization or "
                                                   "remove `export C`",
                                               f.m_Span);
                    });
                if (k_Outcome.m_Bail != SemaBailKind::None)
                {
                    return k_Outcome.m_Bail;
                }
            }
        }
    }
    return SemaBailKind::None;
}

} // namespace

void CheckDeferredBodyObligations(Program& program, const PhaseUnits& units,
                                  const std::vector<DefaultConformanceUse>& defaultConformanceUses,
                                  std::span<const DeferredUnitChecks> unitChecks)
{
    // UA.2 & UA.4: eager E0806 / meta::Record check for concrete generic calls and
    // derived interface default bodies (errors reported at call / conformance site).
    ConstForRequirements reqsByFn;
    GenericCallEdges edgesByFn;
    StaticAssertMap assertsByFn;
    std::vector<std::unique_ptr<ProgramStaticAssertReq>> specStaticAsserts;
    std::vector<ProgramStaticAssertReq> pendingSpecStaticAsserts;
    std::shared_ptr<ProgramBodyChecks> savedNonRoot;
    if (!units.RootOnly())
    {
        savedNonRoot = std::make_shared<ProgramBodyChecks>();
        if (units.HasHydrated() && program.m_NonRootBodyChecks)
        {
            *savedNonRoot = *program.m_NonRootBodyChecks;
            for (const auto& req : savedNonRoot->m_ConstForReqs)
            {
                reqsByFn[req.m_Fn].push_back(req);
            }
            for (const auto& edge : savedNonRoot->m_GenericEdges)
            {
                edgesByFn[edge.m_Caller].push_back(edge);
            }
        }
    }
    else if (program.m_NonRootBodyChecks)
    {
        savedNonRoot = program.m_NonRootBodyChecks;
        for (const auto& req : savedNonRoot->m_ConstForReqs)
        {
            reqsByFn[req.m_Fn].push_back(req);
        }
        for (const auto& edge : savedNonRoot->m_GenericEdges)
        {
            edgesByFn[edge.m_Caller].push_back(edge);
        }
        for (const auto& req : savedNonRoot->m_StaticAssertReqs)
        {
            assertsByFn[req.m_Fn].push_back(&req);
        }
    }
    const auto k_RetainChecks = [&](const Unit* unit)
    {
        return !units.RootOnly() && savedNonRoot &&
               (units.RetainEntryChecks() || unit != program.m_Units.front().get());
    };
    for (const auto& entry : unitChecks)
    {
        const bool k_Retain = k_RetainChecks(entry.m_Unit);
        for (const auto& req : entry.m_ConstForReqs)
        {
            reqsByFn[req.m_Fn].push_back(req);
            if (k_Retain)
            {
                savedNonRoot->m_ConstForReqs.push_back(req);
            }
        }
        for (const auto& edge : entry.m_GenericEdges)
        {
            edgesByFn[edge.m_Caller].push_back(edge);
            if (k_Retain)
            {
                savedNonRoot->m_GenericEdges.push_back(edge);
            }
        }
        for (const auto& req : entry.m_StaticAssertReqs)
        {
            if (k_Retain)
            {
                savedNonRoot->m_StaticAssertReqs.push_back(req);
            }
            else
            {
                assertsByFn[req.m_Fn].push_back(&req);
            }
        }
    }
    if (!units.RootOnly() && savedNonRoot)
    {
        // Populate `assertsByFn` from `savedNonRoot->static_assert_reqs` ONLY after the
        // append loop completes so vector reallocation never invalidates pointers.
        for (const auto& req : savedNonRoot->m_StaticAssertReqs)
        {
            assertsByFn[req.m_Fn].push_back(&req);
        }
    }
    // Specialize any dual-kind (`Record` + `Enum`) default body per conformance unit into
    // single-kind helper templates so instantiation sees only matching `const for` arms and
    // private struct fields of `Self` remain visible to `T`'s own module.
    SpecializeDualKindDefaults(program, defaultConformanceUses, k_RetainChecks, savedNonRoot, reqsByFn, edgesByFn,
                               assertsByFn, specStaticAsserts, pendingSpecStaticAsserts);
    if (!units.RootOnly() && savedNonRoot)
    {
        program.m_NonRootBodyChecks = savedNonRoot;
    }
    const auto k_CheckBail = [](SemaBailKind bail)
    {
        if (bail != SemaBailKind::None)
        {
            SetThreadBail(bail);
            return true;
        }
        return false;
    };
    if (k_CheckBail(
            CheckDefaultConformanceUses(program, defaultConformanceUses, unitChecks, reqsByFn, edgesByFn, assertsByFn)))
    {
        return;
    }
    if (!assertsByFn.empty())
    {
        const VerdictBypassContext k_AssertBypassCtx(program);
        if (k_CheckBail(CheckConcreteStaticAsserts(program, assertsByFn, reqsByFn, edgesByFn, &k_AssertBypassCtx,
                                                   [&](const auto& checkCalls)
                                                   {
                                                       for (const auto& entry : unitChecks)
                                                       {
                                                           checkCalls(entry.m_ConcreteCalls);
                                                       }
                                                   })))
        {
            return;
        }
    }
    CheckConcreteCalls(program, reqsByFn, edgesByFn,
                       [&](const auto& pass)
                       {
                           for (const auto& entry : unitChecks)
                           {
                               pass.Check(entry.m_ConcreteCalls);
                               if (HasThreadBail())
                               {
                                   return;
                               }
                           }
                       });
    if (k_CheckBail(CurrentThreadBail()))
    {
        return;
    }
    if (k_CheckBail(CheckGenericCExports(program, units, unitChecks, edgesByFn)))
    {
        return;
    }
    if (!units.RootOnly() && savedNonRoot && !pendingSpecStaticAsserts.empty())
    {
        savedNonRoot->m_StaticAssertReqs.insert(savedNonRoot->m_StaticAssertReqs.end(),
                                                std::make_move_iterator(pendingSpecStaticAsserts.begin()),
                                                std::make_move_iterator(pendingSpecStaticAsserts.end()));
    }
}

auto CheckDirtyDeferredObligations(Program& program,
                                   std::span<const std::span<const ConcreteGenericCall>> concreteCallLists)
    -> SemaBailKind
{
    if (!program.m_NonRootBodyChecks)
    {
        return SemaBailKind::None;
    }
    const auto& savedNr = program.m_NonRootBodyChecks;
    ConstForRequirements reqsByFn;
    GenericCallEdges edgesByFn;
    StaticAssertMap assertsByFn;
    for (const auto& req : savedNr->m_ConstForReqs)
    {
        reqsByFn[req.m_Fn].push_back(req);
    }
    for (const auto& edge : savedNr->m_GenericEdges)
    {
        edgesByFn[edge.m_Caller].push_back(edge);
    }
    for (const auto& req : savedNr->m_StaticAssertReqs)
    {
        assertsByFn[req.m_Fn].push_back(&req);
    }
    if (const auto k_Bail = CheckConcreteStaticAsserts(program, assertsByFn, reqsByFn, edgesByFn, nullptr,
                                                       [&](const auto& checkCalls)
                                                       {
                                                           for (const auto& calls : concreteCallLists)
                                                           {
                                                               checkCalls(calls);
                                                           }
                                                       });
        k_Bail != SemaBailKind::None)
    {
        return k_Bail;
    }
    CheckConcreteCalls(program, reqsByFn, edgesByFn,
                       [&](const auto& pass)
                       {
                           for (const auto& calls : concreteCallLists)
                           {
                               pass.Check(calls);
                               if (HasThreadBail())
                               {
                                   return;
                               }
                           }
                       });
    return CurrentThreadBail();
}

} // namespace Agni
