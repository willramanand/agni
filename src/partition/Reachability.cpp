#include "partition/Reachability.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/LinkName.hpp"
#include "model/Program.hpp"
#include "model/StatementQueries.hpp"
#include "model/TestFilter.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "partition/ExpandedAsync.hpp"
#include "partition/Partition.hpp"
#include "partition/ReachWalk.hpp"
#include "platform/Environment.hpp"
#include "source/Span.hpp"
#include "TypedWalk.hpp"

namespace Agni
{

using ReachInternal::CollectConcreteNominalsImpl;
using ReachInternal::ForEachDynConformanceMethod;
using TypedWalk::WalkReachExprImpl;
using TypedWalk::WalkReachStmtImpl;

auto ReachabilityEnabled(const ReachabilityOptions& opts) -> bool
{
    if (opts.m_Disabled)
    {
        return false;
    }
    const auto k_Raw = TryEnvironmentValue("AGNI_INTERNAL_REACHABILITY");
    return !k_Raw || !*k_Raw || **k_Raw != "off";
}
auto ComputeReachability(const Program& program, Partition& partition, const ReachabilityOptions& opts,
                         const ReachabilityExpander& expander, const ReachabilityReplay& replay)
    -> std::expected<Reachability, ReachabilityError>
{
    Reachability reach;
    if (!ReachabilityEnabled(opts))
    {
        reach.m_Pruned = false;
        return reach;
    }
    reach.m_Pruned = true;
    if (program.m_Units.empty())
    {
        return reach;
    }
    std::optional<ReachabilityError> fatalError;
    const auto k_VerifyDemand = TryEnvironmentValue("AGNI_INTERNAL_VERIFY_DEMAND_GRAPH");
    if (k_VerifyDemand && *k_VerifyDemand && **k_VerifyDemand == "1")
    {
        reach.m_DemandGraph.emplace();
    }
    std::string activeSourceNode;
    bool seedingRoots = false;
    std::unordered_set<std::string> asyncDemandNodes;
    auto fnDemandNode = [](const Function* f) -> std::string
    {
        return f->m_LinkName.empty() ? f->m_Name : f->m_LinkName;
    };
    auto staticDemandNode = [](const GlobalDeclaration* g) -> std::string
    {
        return "static:" + (g->m_LinkName.empty() ? g->m_Name : g->m_LinkName);
    };
    auto constDemandNode = [](const Constant* c) -> std::string
    {
        return "const:" + (c->m_LinkName.empty() ? c->m_Name : c->m_LinkName);
    };
    auto nominalDemandNode = [](std::string_view name) -> std::string
    {
        return "type:" + std::string(name);
    };

    std::unordered_map<const Function*, size_t> fnUnit;
    size_t estFns = 0;
    for (const auto& u : program.m_Units)
    {
        estFns += u->m_Module.m_Functions.size() + u->m_Module.m_SynthesizedMethods.size();
    }
    fnUnit.reserve(estFns);
    reach.m_ReachableFunctions.reserve(estFns);
    std::vector<std::unordered_map<std::string_view, const Function*>> unitExternFns(program.m_Units.size());
    std::vector<std::unordered_map<std::string_view, const GlobalDeclaration*>> unitExternGlobals(
        program.m_Units.size());
    for (size_t u = 0; u < program.m_Units.size(); ++u)
    {
        for (const auto& f : program.m_Units[u]->m_Module.m_Functions)
        {
            fnUnit.emplace(&f, u);
            if (f.m_CAbi == Function::CAbi::Extern && !f.m_LinkName.empty())
            {
                unitExternFns[u].emplace(f.m_LinkName, &f);
            }
            if (f.m_AsyncPoll)
            {
                fnUnit.emplace(f.m_AsyncPoll, u);
            }
        }
        for (const auto& fp : program.m_Units[u]->m_Module.m_SynthesizedMethods)
        {
            fnUnit.emplace(fp.get(), u);
            if (fp->m_AsyncPoll)
            {
                fnUnit.emplace(fp->m_AsyncPoll, u);
            }
        }
        for (const auto& g : program.m_Units[u]->m_Module.m_Globals)
        {
            if (g.m_CExtern)
            {
                const std::string_view k_Sym =
                    g.m_LinkName.empty() ? std::string_view(g.m_Name) : std::string_view(g.m_LinkName);
                if (!k_Sym.empty())
                {
                    unitExternGlobals[u].emplace(k_Sym, &g);
                }
            }
        }
    }
    auto requireFnUnit = [&](const Function* f) -> std::optional<size_t>
    {
        const auto k_It = fnUnit.find(f);
        if (k_It == fnUnit.end())
        {
            if (!fatalError)
            {
                fatalError = ReachabilityError{ReachabilityError::Kind::InternalError,
                                               "internal compiler error: missing declaring unit for reachable "
                                               "function '" +
                                                   f->m_LinkName + "'"};
            }
            return std::nullopt;
        }
        return k_It->second;
    };

    struct InstReq
    {
        std::shared_ptr<const InstanceCall> m_Call;
        Span m_Span;
        size_t m_SpanUnit;
    };

    std::vector<const Function*> fnWorklist;
    fnWorklist.reserve(std::min<size_t>(estFns, 1024));
    std::vector<InstReq> instWorklist;
    std::vector<std::string_view> nominalWorklist;
    nominalWorklist.reserve(256);
    std::unordered_set<const Constant*> seenConstants;
    std::unordered_set<std::string_view> seenNominals;
    seenNominals.reserve(256);
    std::unordered_set<std::string> seenInstKeys;

    // For summary-eligible non-root units (dependencies/stdlib in per-unit
    // non-library builds): prune completely dead units (0 CGUs), but once a unit
    // is live, retain all its non-generic functions and statics stably so caller
    // edits never churn CGU keys, reshuffle LPT buckets, or trigger SummaryStale.
    const bool k_SummaryEligibleUnits = !opts.m_WholeProgram && !opts.m_Library && opts.m_FuzzTarget.empty();
    std::vector<uint8_t> unitExpanded(program.m_Units.size(), 0);
    std::vector<uint8_t> replayedUnitInsts(program.m_Units.size(), 0);
    std::function<void(size_t)> markUnitLiveIfSummaryEligible;

    std::function<void(const Type&)> markType;
    auto markFn = [&](const Function* f)
    {
        if (!f || f->m_Builtin || !f->m_Generics.empty() || f->m_Instance)
        {
            return;
        }
        if (f->m_CAbi == Function::CAbi::Extern)
        {
            if (reach.m_ReachableExternFunctions.insert(f).second)
            {
                markType(f->m_Result);
                for (const auto& p : f->m_Parameters)
                {
                    markType(p.m_Type);
                }
            }
            return;
        }
        const auto k_U = requireFnUnit(f);
        if (!k_U)
        {
            return;
        }
        if (reach.m_DemandGraph)
        {
            const std::string k_Node = fnDemandNode(f);
            if (seedingRoots)
            {
                reach.m_DemandGraph->AddRoot(k_Node);
            }
            else if (!activeSourceNode.empty())
            {
                reach.m_DemandGraph->AddEdge(activeSourceNode, k_Node);
            }
        }
        if (reach.m_ReachableFunctions.insert(f).second)
        {
            fnWorklist.push_back(f);
            if (reach.m_DemandGraph)
            {
                const bool k_WasSeeding = seedingRoots;
                const std::string k_SavedSource = activeSourceNode;
                seedingRoots = false;
                activeSourceNode = fnDemandNode(f);
                markUnitLiveIfSummaryEligible(*k_U);
                activeSourceNode = k_SavedSource;
                seedingRoots = k_WasSeeding;
            }
            else
            {
                markUnitLiveIfSummaryEligible(*k_U);
            }
        }
    };

    auto markNominalName = [&](std::string_view name)
    {
        if (!name.empty() && name != "void")
        {
            if (reach.m_DemandGraph && !activeSourceNode.empty())
            {
                reach.m_DemandGraph->AddEdge(activeSourceNode, nominalDemandNode(name));
            }
            if (seenNominals.insert(name).second)
            {
                nominalWorklist.push_back(name);
            }
        }
    };

    markType = [&](const Type& rootType)
    {
        CollectConcreteNominalsImpl(rootType, markNominalName);
    };

    auto queueInstance = [&](const std::shared_ptr<const InstanceCall>& call, Span span, size_t spanUnit)
    {
        if (!call || !call->m_Generic || call->m_Generic->m_Builtin)
        {
            return;
        }
        for (const auto& arg : call->m_Args)
        {
            if (TypeMentionsAnyParameter(arg))
            {
                return;
            }
        }
        const std::string k_Link = InstanceLinkName(call->m_Generic->m_LinkName, call->m_Args);
        if (reach.m_DemandGraph && !activeSourceNode.empty())
        {
            reach.m_DemandGraph->AddEdge(activeSourceNode, k_Link);
        }
        if (seenInstKeys.insert(k_Link).second)
        {
            instWorklist.push_back({call, span, spanUnit});
        }
    };

    size_t activeUnit = 0;
    std::function<void(const Expr&)> walkExprNode;
    std::function<void(const Constant*)> markConstant = [&](const Constant* c)
    {
        if (!c)
        {
            return;
        }
        std::string savedSource;
        if (reach.m_DemandGraph)
        {
            const std::string k_ConstNode = constDemandNode(c);
            if (!activeSourceNode.empty())
            {
                reach.m_DemandGraph->AddEdge(activeSourceNode, k_ConstNode);
            }
            savedSource = activeSourceNode;
            activeSourceNode = k_ConstNode;
        }
        if (!seenConstants.insert(c).second)
        {
            if (reach.m_DemandGraph)
            {
                activeSourceNode = std::move(savedSource);
            }
            return;
        }
        markType(c->m_Type);
        if (c->m_Expr)
        {
            WalkReachExprImpl(
                *c->m_Expr, walkExprNode,
                [&](const Stmt& st)
                {
                    WalkReachStmtImpl(st, walkExprNode, markType);
                },
                markType);
        }
        if (reach.m_DemandGraph)
        {
            activeSourceNode = std::move(savedSource);
        }
    };

    std::function<void(const GlobalDeclaration*)> markStatic = [&](const GlobalDeclaration* g)
    {
        if (!g || !g->m_IsStatic)
        {
            return;
        }
        std::string savedSource;
        if (reach.m_DemandGraph)
        {
            const std::string k_StaticNode = staticDemandNode(g);
            if (!activeSourceNode.empty())
            {
                reach.m_DemandGraph->AddEdge(activeSourceNode, k_StaticNode);
            }
            savedSource = activeSourceNode;
            activeSourceNode = k_StaticNode;
        }
        if (reach.m_ReachableStatics.insert(g).second)
        {
            markType(g->m_Type);
            if (g->m_Initializer)
            {
                const size_t k_SavedUnit = activeUnit;
                activeUnit = g->m_Unit;
                WalkReachExprImpl(
                    *g->m_Initializer, walkExprNode,
                    [&](const Stmt& st)
                    {
                        WalkReachStmtImpl(st, walkExprNode, markType);
                    },
                    markType);
                activeUnit = k_SavedUnit;
            }
            markUnitLiveIfSummaryEligible(g->m_Unit);
        }
        if (reach.m_DemandGraph)
        {
            activeSourceNode = std::move(savedSource);
        }
    };

    markUnitLiveIfSummaryEligible = [&](size_t u)
    {
        if (!k_SummaryEligibleUnits || u == 0 || u >= program.m_Units.size() || unitExpanded[u])
        {
            return;
        }
        unitExpanded[u] = true;
        const auto& mod = program.m_Units[u]->m_Module;
        for (const auto& uf : mod.m_Functions)
        {
            if (uf.m_CAbi != Function::CAbi::Extern && uf.m_Generics.empty() && !uf.m_Test && !uf.m_Bench)
            {
                markFn(&uf);
            }
        }
        for (const auto& ufp : mod.m_SynthesizedMethods)
        {
            if (ufp->m_Generics.empty())
            {
                markFn(ufp.get());
            }
        }
        for (const auto& ug : mod.m_Globals)
        {
            if (ug.m_IsStatic)
            {
                markStatic(&ug);
            }
        }
    };

    auto markLinkName = [&](std::string_view link)
    {
        if (link.empty())
        {
            return;
        }
        if (activeUnit < unitExternFns.size())
        {
            if (const auto k_Ufit = unitExternFns[activeUnit].find(link); k_Ufit != unitExternFns[activeUnit].end())
            {
                markFn(k_Ufit->second);
                return;
            }
        }
        if (const auto k_Fit = partition.m_Functions.find(link); k_Fit != partition.m_Functions.end())
        {
            markFn(k_Fit->second);
            return;
        }
        if (const auto k_Sit = partition.m_Statics.find(link); k_Sit != partition.m_Statics.end())
        {
            markStatic(k_Sit->second);
            return;
        }
        if (const auto k_Cit = partition.m_Constants.find(link); k_Cit != partition.m_Constants.end())
        {
            markConstant(k_Cit->second);
            return;
        }
        if (activeUnit < unitExternGlobals.size())
        {
            if (const auto k_Ugit = unitExternGlobals[activeUnit].find(link);
                k_Ugit != unitExternGlobals[activeUnit].end())
            {
                const GlobalDeclaration* g = k_Ugit->second;
                if (reach.m_ReachableExternGlobals.insert(g).second)
                {
                    markType(g->m_Type);
                }
                return;
            }
        }
        if (const auto k_Git = partition.m_ForeignGlobals.find(link); k_Git != partition.m_ForeignGlobals.end())
        {
            const GlobalDeclaration* g = k_Git->second;
            if (reach.m_ReachableExternGlobals.insert(g).second)
            {
                markType(g->m_Type);
            }
            return;
        }
    };

    walkExprNode = [&](const Expr& e)
    {
        if (e.m_InstanceCall && !e.m_InstanceCall->m_Generic->m_Builtin)
        {
            queueInstance(e.m_InstanceCall, e.m_Span, activeUnit);
        }
        if (!e.m_LinkName.Empty() && e.m_Kind != Expr::Kind::Cast)
        {
            markLinkName(e.m_LinkName);
        }
        if (e.m_Kind == Expr::Kind::Cast &&
            (e.m_DynInterface || e.m_Type.InterfaceReference() || e.m_Type.OwnedClosure()))
        {
            for (const auto& slot : e.m_FieldNames)
            {
                markLinkName(slot);
            }
            if (e.m_DynSlotCalls)
            {
                for (const auto& call : *e.m_DynSlotCalls)
                {
                    if (call)
                    {
                        queueInstance(call, e.m_Span, activeUnit);
                    }
                }
            }
            ForEachDynConformanceMethod(program, e,
                                        [&](const Function* m)
                                        {
                                            markFn(m);
                                        });
        }
    };

    const auto k_WalkFunctionBody = [&](const Function& f, size_t unitIdx)
    {
        activeUnit = unitIdx;
        markType(f.m_Result);
        for (const auto& p : f.m_Parameters)
        {
            markType(p.m_Type);
        }
        if (f.m_AsyncOp)
        {
            markType(f.m_AsyncOp->m_Type);
        }
        if (f.m_AsyncPoll)
        {
            if (reach.m_DemandGraph && !activeSourceNode.empty() && f.m_AsyncPoll->m_Generics.empty())
            {
                const std::string k_PollNode = fnDemandNode(f.m_AsyncPoll);
                reach.m_DemandGraph->AddEdge(activeSourceNode, k_PollNode);
                asyncDemandNodes.insert(k_PollNode);
            }
            markFn(f.m_AsyncPoll);
        }
        if (f.m_AsyncBody)
        {
            if (reach.m_DemandGraph && !activeSourceNode.empty() && f.m_AsyncBody->m_Generics.empty())
            {
                const std::string k_BodyNode = fnDemandNode(f.m_AsyncBody);
                reach.m_DemandGraph->AddEdge(activeSourceNode, k_BodyNode);
                asyncDemandNodes.insert(k_BodyNode);
            }
            markFn(f.m_AsyncBody);
        }
        if (f.m_SummarySkipped)
        {
            const auto* outgoing = replay.Outgoing(unitIdx, f);
            if (!outgoing)
            {
                if (!fatalError)
                {
                    fatalError = ReachabilityError{ReachabilityError::Kind::SummaryStale, {}};
                }
                return;
            }
            for (const auto& c : outgoing->m_Callees)
            {
                markLinkName(c);
            }
            for (const auto& t : outgoing->m_NominalTypes)
            {
                markNominalName(t);
            }
            const auto k_QueueCalls = [&](std::span<const ReachabilityReplay::Call> calls)
            {
                for (const auto& call : calls)
                {
                    if (call && call->m_Generic && !call->m_Generic->m_Builtin)
                    {
                        queueInstance(call, call->m_Generic->m_Span, unitIdx);
                    }
                }
            };
            k_QueueCalls(replay.FunctionCalls(f));
            if (!replayedUnitInsts[unitIdx] && unitIdx < replay.m_ByUnit.size())
            {
                replayedUnitInsts[unitIdx] = 1;
                k_QueueCalls(replay.m_ByUnit[unitIdx]);
            }
            return;
        }
        if (f.m_Body)
        {
            WalkReachStmtImpl(*f.m_Body, walkExprNode, markType);
        }
    };

    // --- Seed Roots ---
    seedingRoots = true;
    const auto& rootPkg = program.m_Units[0]->m_PackageId;
    if (opts.m_IsExec && !opts.m_TestBuild && !opts.m_BenchBuild && opts.m_FuzzTarget.empty())
    {
        for (const auto& f : program.m_Units[0]->m_Module.m_Functions)
        {
            if (f.m_Name == "main")
            {
                markFn(&f);
            }
        }
    }
    if (!opts.m_FuzzTarget.empty())
    {
        if (const auto k_Found = partition.m_Functions.find(opts.m_FuzzTarget); k_Found != partition.m_Functions.end())
        {
            markFn(k_Found->second);
        }
        else
        {
            for (const auto& f : program.m_Units[0]->m_Module.m_Functions)
            {
                if (f.m_Name == opts.m_FuzzTarget || f.m_LinkName == opts.m_FuzzTarget)
                {
                    markFn(&f);
                }
            }
        }
    }
    for (size_t u = 0; u < program.m_Units.size(); ++u)
    {
        const auto& unit = *program.m_Units[u];
        const bool k_RootUserUnit = !unit.m_ShippedStd && unit.m_PackageId == rootPkg;
        for (const auto& f : unit.m_Module.m_Functions)
        {
            const bool k_TestRoot = k_RootUserUnit && opts.m_TestBuild && (f.m_Test || f.m_Bench) &&
                                    UnitTestMatchesFilter(unit, f, opts.m_TestFilter);
            const bool k_BenchRoot = k_RootUserUnit && opts.m_BenchBuild && f.m_Bench;
            if (f.m_CAbi == Function::CAbi::Export || f.m_PanicHook || k_TestRoot || k_BenchRoot)
            {
                markFn(&f);
            }
        }
    }

    // --- Fixpoint Worklist ---
    seedingRoots = false;
    size_t walkedInstances = 0;
    while (!fatalError && (!fnWorklist.empty() || !nominalWorklist.empty() || !instWorklist.empty()))
    {
        while (!fatalError && !fnWorklist.empty())
        {
            const Function* f = fnWorklist.back();
            fnWorklist.pop_back();
            if (reach.m_DemandGraph)
            {
                activeSourceNode = fnDemandNode(f);
            }
            const auto k_UnitOpt = requireFnUnit(f);
            if (!k_UnitOpt)
            {
                break;
            }
            const size_t k_UnitIdx = *k_UnitOpt;
            const Function* walked = f;
            if (program.m_HasConstFor && !f->m_SummarySkipped && f->m_Body && !f->m_AsyncBody &&
                ContainsConstFor(*f->m_Body) && expander.m_ExpandConcrete)
            {
                const Function*& exp = reach.m_ExpandedNonGeneric[f];
                if (!exp)
                {
                    exp = expander.m_ExpandConcrete(*f, k_UnitIdx);
                    if (Function* mutExp = FindMutableExpanded(partition, *f, exp);
                        mutExp && (f->m_AsyncFunction || f->m_AsyncOp || f->m_AsyncPoll))
                    {
                        CopyAsyncMetadata(*f, *mutExp);
                    }
                    reach.m_ReachableFunctions.insert(exp);
                    fnUnit.emplace(exp, k_UnitIdx);
                    if (partition.m_Exported.contains(f))
                    {
                        partition.m_Exported.insert(exp);
                    }
                    partition.m_Functions[exp->m_LinkName] = exp;
                    if (partition.m_CrossUnitInline)
                    {
                        partition.m_FunctionUnits.emplace(exp, k_UnitIdx);
                    }
                }
                walked = exp;
            }
            k_WalkFunctionBody(*walked, k_UnitIdx);
        }
        while (!fatalError && !nominalWorklist.empty())
        {
            const std::string_view k_Name = nominalWorklist.back();
            nominalWorklist.pop_back();
            if (reach.m_DemandGraph)
            {
                activeSourceNode = nominalDemandNode(k_Name);
            }
            if (program.m_Structures)
            {
                if (const auto k_SIt = program.m_Structures->find(k_Name); k_SIt != program.m_Structures->end())
                {
                    const Structure* s = k_SIt->second;
                    if (s->m_Destructor)
                    {
                        markFn(s->m_Destructor);
                    }
                    if (s->m_InstanceOf && s->m_InstanceOf->m_Destructor && !s->m_Poisoned &&
                        std::ranges::none_of(s->m_InstanceArgs, TypeMentionsAnyParameter))
                    {
                        if (reach.m_ReachableGenericDestructors.emplace(k_Name).second)
                        {
                            const auto k_Call = std::make_shared<InstanceCall>();
                            k_Call->m_Generic = s->m_InstanceOf->m_Destructor;
                            k_Call->m_Args = s->m_InstanceArgs;
                            const auto k_U = requireFnUnit(k_Call->m_Generic);
                            if (!k_U)
                            {
                                break;
                            }
                            queueInstance(k_Call, k_Call->m_Generic->m_Span, *k_U);
                        }
                    }
                    if (s->m_Closure)
                    {
                        if (s->m_Closure->m_Generics.empty())
                        {
                            markFn(s->m_Closure);
                        }
                        else if (s->m_InstanceOf && s->m_InstanceOf->m_Closure &&
                                 std::ranges::none_of(s->m_InstanceArgs, TypeMentionsAnyParameter))
                        {
                            const auto k_Call = std::make_shared<InstanceCall>();
                            k_Call->m_Generic = s->m_InstanceOf->m_Closure;
                            k_Call->m_Args = s->m_InstanceArgs;
                            const auto k_U = requireFnUnit(k_Call->m_Generic);
                            if (!k_U)
                            {
                                break;
                            }
                            queueInstance(k_Call, k_Call->m_Generic->m_Span, *k_U);
                        }
                    }
                    for (const auto& field : s->m_Fields)
                    {
                        markType(field.m_Type);
                    }
                    for (const auto& arg : s->m_InstanceArgs)
                    {
                        markType(arg);
                    }
                    continue;
                }
            }
            if (program.m_Enumerations)
            {
                if (const auto k_EIt = program.m_Enumerations->find(k_Name); k_EIt != program.m_Enumerations->end())
                {
                    const Enumeration* en = k_EIt->second;
                    if (en->m_Destructor)
                    {
                        markFn(en->m_Destructor);
                    }
                    if (en->m_InstanceOf && en->m_InstanceOf->m_Destructor && !en->m_Poisoned &&
                        std::ranges::none_of(en->m_InstanceArgs, TypeMentionsAnyParameter))
                    {
                        if (reach.m_ReachableGenericDestructors.emplace(k_Name).second)
                        {
                            const auto k_Call = std::make_shared<InstanceCall>();
                            k_Call->m_Generic = en->m_InstanceOf->m_Destructor;
                            k_Call->m_Args = en->m_InstanceArgs;
                            const auto k_U = requireFnUnit(k_Call->m_Generic);
                            if (!k_U)
                            {
                                break;
                            }
                            queueInstance(k_Call, k_Call->m_Generic->m_Span, *k_U);
                        }
                    }
                    if (en->m_ReprType)
                    {
                        markType(*en->m_ReprType);
                    }
                    for (const auto& variant : en->m_Variants)
                    {
                        for (const auto& field : variant.m_Fields)
                        {
                            markType(field.m_Type);
                        }
                    }
                    for (const auto& arg : en->m_InstanceArgs)
                    {
                        markType(arg);
                    }
                }
            }
        }
        if (!fatalError && !instWorklist.empty())
        {
            const InstReq k_Req = std::move(instWorklist.back());
            instWorklist.pop_back();
            if (expander.m_Instantiate)
            {
                expander.m_Instantiate(k_Req.m_Call, k_Req.m_Span, k_Req.m_SpanUnit);
            }
            while (!fatalError && walkedInstances < partition.m_Instances.size())
            {
                const size_t k_Idx = walkedInstances++;
                const size_t k_InstUnit =
                    k_Idx < partition.m_InstanceUnits.size() ? partition.m_InstanceUnits[k_Idx] : 0;
                if (reach.m_DemandGraph)
                {
                    activeSourceNode = fnDemandNode(partition.m_Instances[k_Idx].get());
                }
                k_WalkFunctionBody(*partition.m_Instances[k_Idx], k_InstUnit);
            }
        }
    }
    if (fatalError)
    {
        return std::unexpected(std::move(*fatalError));
    }
    if (reach.m_DemandGraph)
    {
        reach.m_DemandGraph->FinalizeFullReachability();
        if (auto diff = reach.m_DemandGraph->VerifyAgainstFullTraversal())
        {
            return std::unexpected(
                ReachabilityError{ReachabilityError::Kind::InternalError,
                                  "internal compiler error: demand graph verification failed: " + *diff});
        }
        // Cross-check DemandGraph reachability against actual Reachability / Partition sets.
        const auto& dgReach = reach.m_DemandGraph->ReachableSet();
        std::unordered_set<std::string> expectedFnNodes;
        expectedFnNodes.reserve(reach.m_ReachableFunctions.size() + partition.m_Instances.size() + seenInstKeys.size() +
                                asyncDemandNodes.size());
        for (const Function* rf : reach.m_ReachableFunctions)
        {
            if (!rf)
            {
                continue;
            }
            const std::string k_Node = fnDemandNode(rf);
            if (!dgReach.contains(k_Node))
            {
                return std::unexpected(ReachabilityError{
                    ReachabilityError::Kind::InternalError,
                    "internal compiler error: demand graph missing reachable function '" + k_Node + "'"});
            }
            expectedFnNodes.insert(k_Node);
        }
        for (const auto& inst : partition.m_Instances)
        {
            if (!inst)
            {
                continue;
            }
            const std::string k_Node = fnDemandNode(inst.get());
            if (!dgReach.contains(k_Node))
            {
                return std::unexpected(ReachabilityError{
                    ReachabilityError::Kind::InternalError,
                    "internal compiler error: demand graph missing reachable instance '" + k_Node + "'"});
            }
            expectedFnNodes.insert(k_Node);
        }
        for (const auto& instKey : seenInstKeys)
        {
            expectedFnNodes.insert(instKey);
        }
        for (const auto& asyncNode : asyncDemandNodes)
        {
            expectedFnNodes.insert(asyncNode);
        }
        std::unordered_set<std::string> expectedStaticNodes;
        expectedStaticNodes.reserve(reach.m_ReachableStatics.size());
        for (const GlobalDeclaration* rg : reach.m_ReachableStatics)
        {
            if (!rg)
            {
                continue;
            }
            const std::string k_Node = staticDemandNode(rg);
            if (!dgReach.contains(k_Node))
            {
                return std::unexpected(ReachabilityError{
                    ReachabilityError::Kind::InternalError,
                    "internal compiler error: demand graph missing reachable static '" + k_Node + "'"});
            }
            expectedStaticNodes.insert(k_Node);
        }
        std::unordered_set<std::string> expectedConstNodes;
        expectedConstNodes.reserve(seenConstants.size());
        // NOLINTNEXTLINE(bugprone-nondeterministic-pointer-iteration-order)
        for (const Constant* rc : seenConstants)
        {
            if (rc)
            {
                expectedConstNodes.insert(constDemandNode(rc));
            }
        }
        for (const auto& node : dgReach)
        {
            if (node.starts_with("static:"))
            {
                if (!expectedStaticNodes.contains(node))
                {
                    return std::unexpected(
                        ReachabilityError{ReachabilityError::Kind::InternalError,
                                          "internal compiler error: demand graph has extra static '" + node + "'"});
                }
            }
            else if (node.starts_with("type:"))
            {
                if (!seenNominals.contains(std::string_view(node).substr(5)))
                {
                    return std::unexpected(
                        ReachabilityError{ReachabilityError::Kind::InternalError,
                                          "internal compiler error: demand graph has extra type '" + node + "'"});
                }
            }
            else if (node.starts_with("const:"))
            {
                if (!expectedConstNodes.contains(node))
                {
                    return std::unexpected(
                        ReachabilityError{ReachabilityError::Kind::InternalError,
                                          "internal compiler error: demand graph has extra const '" + node + "'"});
                }
            }
            else if (!expectedFnNodes.contains(node))
            {
                return std::unexpected(
                    ReachabilityError{ReachabilityError::Kind::InternalError,
                                      "internal compiler error: demand graph has extra function '" + node + "'"});
            }
        }
    }
    return reach;
}

} // namespace Agni
