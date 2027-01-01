#include "partition/InstancePlan.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "base/StringHash.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "model/Arena.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/StatementQueries.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "partition/ExpandedAsync.hpp"
#include "partition/InstanceCounters.hpp"
#include "partition/InstanceQueries.hpp"
#include "partition/InstanceRecheck.hpp"
#include "partition/InstanceShards.hpp"
#include "partition/InstanceWalk.hpp"
#include "partition/Instantiator.hpp"
#include "partition/Partition.hpp"
#include "partition/Reachability.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"

namespace Agni
{

namespace
{
// Runs on normal return and on unwind (when callbacks into sema/borrow still
// throw Stop prior to Wave R6e). Does not itself depend on EH.
struct MergeDiagnosticsGuard
{
    Source& m_Root;
    size_t m_RootStart;
    std::vector<std::pair<const Source*, size_t>> m_Starts;

    template <typename Units>
    MergeDiagnosticsGuard(Source& rootIn, const Units& units) : m_Root(rootIn), m_RootStart(rootIn.m_Diagnostics.size())
    {
        m_Starts.reserve(units.size());
        for (const auto& unit : units)
        {
            m_Starts.emplace_back(unit->m_Source, unit->m_Source->m_Diagnostics.size());
        }
    }

    ~MergeDiagnosticsGuard()
    {
        for (const auto& [k_Source, k_Start] : m_Starts)
        {
            if (k_Source != &m_Root && k_Start < k_Source->m_Diagnostics.size())
            {
                m_Root.m_Diagnostics.insert(m_Root.m_Diagnostics.end(),
                                            k_Source->m_Diagnostics.begin() + static_cast<std::ptrdiff_t>(k_Start),
                                            k_Source->m_Diagnostics.end());
            }
        }
        std::stable_sort(m_Root.m_Diagnostics.begin() + static_cast<std::ptrdiff_t>(m_RootStart),
                         m_Root.m_Diagnostics.end(),
                         [](const Diagnostic& a, const Diagnostic& b)
                         {
                             return a.m_Sequence < b.m_Sequence;
                         });
    }

    MergeDiagnosticsGuard(const MergeDiagnosticsGuard&) = delete;
    auto operator=(const MergeDiagnosticsGuard&) -> MergeDiagnosticsGuard& = delete;
};

void PlaceInstancesIn(Program& program, Partition& result, InstanceCounters counters, InstanceCheck& check);

void MarkGenericUnitExports(const Program& program, Partition& result)
{
    for (size_t u = 0; u < program.m_Units.size(); ++u)
    {
        for (const auto& f : program.m_Units[u]->m_Module.m_Functions)
        {
            if (!f.m_Generics.empty())
            {
                // D116: an instance in another CGU may call this unit's private
                // functions.
                for (const auto& g : program.m_Units[u]->m_Module.m_Functions)
                {
                    if (g.m_Generics.empty())
                    {
                        result.m_Exported.insert(&g);
                        if (g.m_AsyncPoll)
                        {
                            result.m_Exported.insert(g.m_AsyncPoll);
                        }
                    }
                }
                for (const auto& gp : program.m_Units[u]->m_Module.m_SynthesizedMethods)
                {
                    if (gp->m_Generics.empty())
                    {
                        result.m_Exported.insert(gp.get());
                        if (gp->m_AsyncPoll)
                        {
                            result.m_Exported.insert(gp->m_AsyncPoll);
                        }
                    }
                }
                break;
            }
        }
    }
}

} // namespace

// HX1.4 (L1438): an instance error lands in the source of the unit that
// declares the generic (a std unit, another module); only the entry source is
// reported, so the diagnostics move there as the borrow check does (D202), or
// the build exits 1 with no diagnostic. Merged on success too, like
// check_borrows, so a diagnostic recorded without a Stop is not dropped.
void PlaceInstances(Program& program, Partition& result, InstanceCounters counters, InstanceCheck& check)
{
    if (program.m_Units.empty())
    {
        PlaceInstancesIn(program, result, counters, check);
        return;
    }
    const MergeDiagnosticsGuard k_Guard(*program.m_Units[0]->m_Source, program.m_Units);
    PlaceInstancesIn(program, result, counters, check);
}

namespace
{
// Visit nested calls in first-use order. Under reachability pruning a
// generic destructor can create new instances during this traversal.
template <typename Discover>
void PlaceRoots(Partition& result, Cgu& cgu, const Instantiator& instantiator, std::vector<size_t>& roots,
                Discover discover)
{
    std::vector<bool> placed(result.m_Instances.size(), false);
    std::vector<size_t> order;
    std::set<size_t> providers;
    std::set<std::string> layoutTypes;
    for (size_t at = 0; at < roots.size(); ++at)
    {
        const size_t k_Index = roots[at];
        if (k_Index >= placed.size())
        {
            placed.resize(result.m_Instances.size(), false);
        }
        if (placed[k_Index])
        {
            continue;
        }
        placed[k_Index] = true;
        order.push_back(k_Index);
        providers.insert(instantiator.m_Owners[k_Index]);
        if ((cgu.m_WholeProgram || instantiator.m_Owners[k_Index] != cgu.m_Unit) &&
            k_Index < instantiator.m_Templates.size() && instantiator.m_Templates[k_Index])
        {
            cgu.m_GenericProviders.emplace_back(instantiator.m_Owners[k_Index], instantiator.m_Templates[k_Index]);
        }
        for (const auto& argument : instantiator.m_ArgsOf[k_Index])
        {
            CollectNamedTypes(argument, layoutTypes);
        }
        providers.insert(instantiator.m_CalleeUnits[k_Index].begin(), instantiator.m_CalleeUnits[k_Index].end());
        for (const size_t k_Callee : instantiator.m_Callees[k_Index])
        {
            roots.push_back(k_Callee);
        }
        discover(k_Index);
    }
    SortUniqueGenericProviders(cgu.m_GenericProviders);
    // P2 b7 (D-P2.49): owned instances live in the instance shards; this CGU
    // only declares the ones it calls. Its key keeps the providers and layouts
    // below (coarse: the declarations need only the generics' signatures,
    // D-P2.51).
    if (!result.m_InstancesOwned)
    {
        for (const size_t k_Index : order)
        {
            cgu.m_Fns.push_back({result.m_InstanceUnits[k_Index], result.m_Instances[k_Index].get()});
        }
        result.m_InstancesPlaced += order.size();
    }
    for (const size_t k_Unit : providers)
    {
        if (cgu.m_WholeProgram || k_Unit != cgu.m_Unit)
        {
            cgu.m_Providers.push_back(k_Unit);
        }
    }
    cgu.m_LayoutTypes.assign(layoutTypes.begin(), layoutTypes.end());
}

void FinishPlacement(const Program& program, Instantiator& instantiator, Partition& result)
{
    // P2 a4: each instance's own layout roots, for a CGU that imports it
    // (copy_key).
    result.m_InstanceLayoutTypes.resize(result.m_Instances.size());
    for (size_t i = 0; i < result.m_Instances.size() && i < instantiator.m_ArgsOf.size(); ++i)
    {
        std::set<std::string> names;
        for (const auto& argument : instantiator.m_ArgsOf[i])
        {
            CollectNamedTypes(argument, names);
        }
        result.m_InstanceLayoutTypes[i].assign(names.begin(), names.end());
    }
    instantiator.FinishFrameLayouts();
    if (result.m_InstancesOwned)
    {
        AssignInstanceShards(program, instantiator, result);
    }
    for (const auto& f : result.m_Instances)
    {
        result.m_Functions.emplace(f->m_LinkName, f.get());
    }
}

void PlaceInstancesIn(Program& program, Partition& result, InstanceCounters counters, InstanceCheck& check)
{
    const AstArenaScope k_ArenaScope(EnsureArena(result).get());
    bool any = false;
    for (size_t u = 0; u < program.m_Units.size(); ++u)
    {
        for (const auto& f : program.m_Units[u]->m_Module.m_Functions)
        {
            if (!f.m_Generics.empty() || (f.m_Body && ContainsConstFor(*f.m_Body)))
            {
                any = true;
                break;
            }
        }
        for (const auto& fp : program.m_Units[u]->m_Module.m_SynthesizedMethods)
        {
            if (!fp->m_Generics.empty() || (fp->m_Body && ContainsConstFor(*fp->m_Body)))
            {
                any = true;
                break;
            }
        }
        if (any)
        {
            break;
        }
    }
    MarkGenericUnitExports(program, result);
    if (!any)
    {
        return; // no generic fn or const for: nothing to walk (gen_project stays
                // as before)
    }
    Instantiator instantiator(program, result, counters);
    // UA.2: expand any non-generic functions holding `const for` before rooting
    // instances.
    std::unordered_map<const Function*, const Function*> expandedNonGeneric;
    std::unordered_map<const Function*, const Function*> expandedAsyncPolls;
    for (auto& cgu : result.m_Cgus)
    {
        for (auto& entry : cgu.m_Fns)
        {
            const Function* orig = entry.m_Function;
            if (!orig->m_Generics.empty() || !orig->m_Body || orig->m_AsyncBody || !ContainsConstFor(*orig->m_Body))
            {
                continue;
            }
            const Function*& exp = expandedNonGeneric[orig];
            if (!exp)
            {
                exp = instantiator.ExpandConcrete(*orig, entry.m_Unit);
                if (instantiator.Bailed())
                {
                    return;
                }
                if (Function* mutExp = FindMutableExpanded(result, *orig, exp);
                    mutExp && (orig->m_AsyncFunction || orig->m_AsyncOp || orig->m_AsyncPoll))
                {
                    if (const Function* expPoll = RebindExpandedAsyncPoll(result, *orig, *mutExp, entry.m_Unit);
                        expPoll && orig->m_AsyncPoll && expPoll != orig->m_AsyncPoll)
                    {
                        expandedAsyncPolls.emplace(orig->m_AsyncPoll, expPoll);
                    }
                }
                if (result.m_Exported.contains(orig))
                {
                    result.m_Exported.insert(exp);
                }
                result.m_Functions[exp->m_LinkName] = exp;
                if (result.m_CrossUnitInline)
                {
                    result.m_FunctionUnits.emplace(exp, entry.m_Unit);
                }
            }
            entry.m_Function = exp;
        }
    }
    ReplacePollInCgus(result, expandedAsyncPolls);
    // c5 slice 5: drop glue of a concrete instance of a generic struct with a
    // destructor calls that destructor's instance; every CGU gets it
    // (program.structures is name-ordered, so the order is deterministic;
    // narrowing to CGUs whose drop glue reaches it = debt). Instantiating a
    // generic fn (or a destructor) makes struct instances on demand
    // (substitute_instance_type: `Holder<T>` in `wrap<u8>`, an instance's fields,
    // enum payloads), so instantiate every CGU's calls and every destructor to a
    // fixpoint first: each round roots the destructors of the struct instances
    // the previous round made.
    std::map<std::string, std::shared_ptr<InstanceCall>> destructors; // by struct name
    std::vector<size_t> owns;
    owns.reserve(result.m_Cgus.size());
    for (const auto& cgu : result.m_Cgus)
    {
        owns.push_back(cgu.m_Fns.size());
    }
    const auto k_OwnRoots = [&](size_t c, std::vector<size_t>& roots)
    {
        const auto& cgu = result.m_Cgus[c];
        for (size_t i = 0; i < owns[c]; ++i)
        {
            const auto [k_Unit, k_Function] = cgu.m_Fns[i];
            auto visit = [&](const Expr& e)
            {
                if (instantiator.Bailed())
                {
                    return;
                }
                if (e.m_InstanceCall)
                {
                    roots.push_back(instantiator.Instantiate(e.m_InstanceCall, e.m_Span, k_Unit));
                    if (instantiator.Bailed())
                    {
                        return;
                    }
                }
                if (e.m_DynSlotCalls)
                { // d1b: a generic instance's vtable slots
                    for (const auto& call : *e.m_DynSlotCalls)
                    {
                        if (call)
                        {
                            roots.push_back(instantiator.Instantiate(call, e.m_Span, k_Unit));
                            if (instantiator.Bailed())
                            {
                                return;
                            }
                        }
                    }
                }
            };
            if (k_Function->m_Body)
            {
                WalkStmt(*k_Function->m_Body, visit);
                if (instantiator.Bailed())
                {
                    return;
                }
            }
        }
    };
    for (bool grew = true; grew;)
    {
        std::vector<std::pair<std::string, std::shared_ptr<InstanceCall>>> fresh;
        for (const auto& [k_Name, k_S] : *program.m_Structures)
        {
            if (!k_S->m_InstanceOf || !k_S->m_InstanceOf->m_Destructor || k_S->m_Poisoned)
            {
                continue;
            }
            if (std::any_of(k_S->m_InstanceArgs.begin(), k_S->m_InstanceArgs.end(),
                            [](const Type& t)
                            {
                                return TypeMentionsAnyParameter(t);
                            }))
            {
                continue;
            }
            if (destructors.contains(k_Name))
            {
                continue;
            }
            auto call = std::make_shared<InstanceCall>();
            call->m_Generic = k_S->m_InstanceOf->m_Destructor;
            call->m_Args = k_S->m_InstanceArgs;
            fresh.emplace_back(k_Name, std::move(call));
        }
        // c5 slice 7 (D486): generic enum destructors root the same way.
        for (const auto& [k_Name, k_En] : *program.m_Enumerations)
        {
            if (!k_En->m_InstanceOf || !k_En->m_InstanceOf->m_Destructor || k_En->m_Poisoned ||
                destructors.contains(k_Name) ||
                std::any_of(k_En->m_InstanceArgs.begin(), k_En->m_InstanceArgs.end(),
                            [](const Type& t)
                            {
                                return TypeMentionsAnyParameter(t);
                            }))
            {
                continue;
            }
            auto call = std::make_shared<InstanceCall>();
            call->m_Generic = k_En->m_InstanceOf->m_Destructor;
            call->m_Args = k_En->m_InstanceArgs;
            fresh.emplace_back(k_Name, std::move(call));
        }
        // Collected first: instantiating below inserts into program.structures /
        // enumerations.
        std::ranges::sort(fresh,
                          [](const auto& a, const auto& b)
                          {
                              return a.first < b.first;
                          });
        const size_t k_Before = program.m_Structures->size() + program.m_Enumerations->size();
        for (auto& [name, call] : fresh)
        {
            instantiator.Instantiate(call, call->m_Generic->m_Span, instantiator.UnitDeclaring(call->m_Generic));
            if (instantiator.Bailed())
            {
                return;
            }
            destructors.emplace(std::move(name), std::move(call));
        }
        std::vector<size_t> scratch;
        for (size_t c = 0; c < result.m_Cgus.size(); ++c)
        {
            k_OwnRoots(c,
                       scratch); // memoized: later rounds only look the instances up
            if (instantiator.Bailed())
            {
                return;
            }
        }
        grew = !fresh.empty() || program.m_Structures->size() + program.m_Enumerations->size() != k_Before;
    }
    for (size_t c = 0; c < result.m_Cgus.size(); ++c)
    {
        auto& cgu = result.m_Cgus[c];
        std::vector<size_t> roots;
        roots.reserve(destructors.size());
        for (const auto& [k_Name, k_Call] : destructors)
        {
            roots.push_back(instantiator.Instantiate(k_Call, k_Call->m_Generic->m_Span,
                                                     instantiator.UnitDeclaring(k_Call->m_Generic)));
            if (instantiator.Bailed())
            {
                return;
            }
        }
        k_OwnRoots(c, roots);
        if (instantiator.Bailed())
        {
            return;
        }

        PlaceRoots(result, cgu, instantiator, roots,
                   [](size_t)
                   {
                   });
    }
    FinishPlacement(program, instantiator, result);
    check(program, instantiator, result, nullptr);
}
} // namespace

ReachablePlan::ReachablePlan() = default;
ReachablePlan::~ReachablePlan() = default;
// NOLINTNEXTLINE(bugprone-exception-escape): MSVC move may allocate
ReachablePlan::ReachablePlan(ReachablePlan&&) noexcept = default;
auto ReachablePlan::operator=(ReachablePlan&&) noexcept -> ReachablePlan& = default;

auto PlanReachableInstances(Program& program, Partition& result, const ReachabilityOptions& opts,
                            const ReachabilityReplay& replay, InstanceCounters counters)
    -> std::expected<ReachablePlan, ReachabilityError>
{
    const AstArenaScope k_ArenaScope(EnsureArena(result).get());
    ReachablePlan plan;
    std::optional<ReachabilityError> reachError;
    MarkGenericUnitExports(program, result);
    const auto k_Run = [&]
    {
        plan.m_Instantiator = std::make_unique<Instantiator>(program, result, counters);
        const ReachabilityExpander k_Expander{
            [&](const Function& f, size_t unit) -> const Function*
            {
                return plan.m_Instantiator->ExpandConcrete(f, unit);
            },
            [&](const std::shared_ptr<const InstanceCall>& call, Span span, size_t spanUnit)
            {
                (void)plan.m_Instantiator->Instantiate(call, span, spanUnit);
            },
        };
        auto reach = ComputeReachability(program, result, opts, k_Expander, replay);
        if (!reach)
        {
            reachError = std::move(reach).error();
            return;
        }
        plan.m_Reach = std::move(*reach);
    };
    if (program.m_Units.empty())
    {
        k_Run();
    }
    else
    {
        const MergeDiagnosticsGuard k_Guard(*program.m_Units[0]->m_Source, program.m_Units);
        k_Run();
    }
    if (reachError)
    {
        return std::unexpected(std::move(*reachError));
    }
    return plan;
}

namespace
{
void CollectGenericDestructorsForFn(const Program& program, const Function& f, size_t fnUnit, const Reachability& reach,
                                    const ReachabilityReplay& replay, Instantiator& instantiator,
                                    std::unordered_set<std::string, StringHash, std::equal_to<>>& seenNominals,
                                    std::vector<size_t>& roots)
{
    if (reach.m_ReachableGenericDestructors.empty())
    {
        return;
    }
    std::vector<std::string> pendingNominals;
    auto pushNominal = [&](std::string_view name)
    {
        if (!name.empty() && name != "void" && !seenNominals.contains(name))
        {
            pendingNominals.emplace_back(name);
            seenNominals.emplace(name);
        }
    };
    const auto k_PushType = [&](const Type& rootType)
    {
        CollectConcreteNominals(rootType, pushNominal);
    };
    k_PushType(f.m_Result);
    for (const auto& p : f.m_Parameters)
    {
        k_PushType(p.m_Type);
    }
    if (f.m_AsyncOp)
    {
        k_PushType(f.m_AsyncOp->m_Type);
    }
    if (f.m_SummarySkipped)
    {
        if (const auto* outgoing = replay.Outgoing(fnUnit, f))
        {
            for (const auto& nom : outgoing->m_NominalTypes)
            {
                pushNominal(nom);
            }
        }
    }
    else if (f.m_Body)
    {
        WalkReachStmt(
            *f.m_Body,
            [](const Expr&)
            {
            },
            k_PushType);
    }
    while (!pendingNominals.empty())
    {
        const std::string k_Name = std::move(pendingNominals.back());
        pendingNominals.pop_back();
        if (program.m_Structures)
        {
            if (const auto k_SIt = program.m_Structures->find(k_Name); k_SIt != program.m_Structures->end())
            {
                const Structure* s = k_SIt->second;
                if (s->m_InstanceOf && s->m_InstanceOf->m_Destructor && !s->m_Poisoned &&
                    reach.m_ReachableGenericDestructors.contains(k_Name))
                {
                    const auto k_Call = std::make_shared<InstanceCall>();
                    k_Call->m_Generic = s->m_InstanceOf->m_Destructor;
                    k_Call->m_Args = s->m_InstanceArgs;
                    roots.push_back(instantiator.Instantiate(k_Call, k_Call->m_Generic->m_Span,
                                                             instantiator.UnitDeclaring(k_Call->m_Generic)));
                    if (instantiator.Bailed())
                    {
                        return;
                    }
                }
                for (const auto& field : s->m_Fields)
                {
                    k_PushType(field.m_Type);
                }
                for (const auto& arg : s->m_InstanceArgs)
                {
                    k_PushType(arg);
                }
                continue;
            }
        }
        if (program.m_Enumerations)
        {
            if (const auto k_EIt = program.m_Enumerations->find(k_Name); k_EIt != program.m_Enumerations->end())
            {
                const Enumeration* en = k_EIt->second;
                if (en->m_InstanceOf && en->m_InstanceOf->m_Destructor && !en->m_Poisoned &&
                    reach.m_ReachableGenericDestructors.contains(k_Name))
                {
                    const auto k_Call = std::make_shared<InstanceCall>();
                    k_Call->m_Generic = en->m_InstanceOf->m_Destructor;
                    k_Call->m_Args = en->m_InstanceArgs;
                    roots.push_back(instantiator.Instantiate(k_Call, k_Call->m_Generic->m_Span,
                                                             instantiator.UnitDeclaring(k_Call->m_Generic)));
                    if (instantiator.Bailed())
                    {
                        return;
                    }
                }
                if (en->m_ReprType)
                {
                    k_PushType(*en->m_ReprType);
                }
                for (const auto& variant : en->m_Variants)
                {
                    for (const auto& field : variant.m_Fields)
                    {
                        k_PushType(field.m_Type);
                    }
                }
                for (const auto& arg : en->m_InstanceArgs)
                {
                    k_PushType(arg);
                }
            }
        }
    }
}
} // namespace

void FinalizeReachableInstances(Program& program, Partition& result, ReachablePlan& plan,
                                const ReachabilityReplay& replay, InstanceCheck& check, uint64_t* borrowWork)
{
    if (!plan.m_Instantiator)
    {
        return;
    }
    const AstArenaScope k_ArenaScope(EnsureArena(result).get());
    const auto k_Finalize = [&]
    {
        auto& instantiator = *plan.m_Instantiator;
        if (!plan.m_Reach.m_ExpandedNonGeneric.empty())
        {
            std::unordered_map<const Function*, const Function*> expandedAsyncPolls;
            std::unordered_map<const Function*, size_t> fnUnits;
            for (const auto& cgu : result.m_Cgus)
            {
                for (const auto& entry : cgu.m_Fns)
                {
                    fnUnits.emplace(entry.m_Function, entry.m_Unit);
                }
            }
            std::vector<std::pair<const Function*, const Function*>> pendingPolls;
            for (const auto& [k_Orig, k_Exp] : plan.m_Reach.m_ExpandedNonGeneric)
            {
                if (!k_Orig || !k_Exp || k_Orig == k_Exp ||
                    (!k_Orig->m_AsyncFunction && !k_Orig->m_AsyncOp && !k_Orig->m_AsyncPoll))
                {
                    continue;
                }
                Function* mutExp = FindMutableExpanded(result, *k_Orig, k_Exp);
                if (!mutExp)
                {
                    continue;
                }
                size_t unitIdx = 0;
                if (const auto k_Uit = fnUnits.find(k_Exp); k_Uit != fnUnits.end())
                {
                    unitIdx = k_Uit->second;
                }
                else if (const auto k_OrigUit = fnUnits.find(k_Orig); k_OrigUit != fnUnits.end())
                {
                    unitIdx = k_OrigUit->second;
                }
                if (const Function* expPoll = RebindExpandedAsyncPoll(result, *k_Orig, *mutExp, unitIdx);
                    expPoll && k_Orig->m_AsyncPoll && expPoll != k_Orig->m_AsyncPoll)
                {
                    expandedAsyncPolls.emplace(k_Orig->m_AsyncPoll, expPoll);
                    pendingPolls.emplace_back(k_Orig->m_AsyncPoll, expPoll);
                }
            }
            ReplacePollInCgus(result, expandedAsyncPolls);
            for (const auto& [k_OrigPoll, k_ExpPoll] : pendingPolls)
            {
                plan.m_Reach.m_ExpandedNonGeneric.emplace(k_OrigPoll, k_ExpPoll);
            }
        }
        const size_t k_NInst = result.m_Instances.size();
        if (k_NInst == 0)
        {
            RecheckInstances(program, result, {}, borrowWork, instantiator.WorkCounters());
            return;
        }
        std::vector<size_t> owns;
        owns.reserve(result.m_Cgus.size());
        for (const auto& cgu : result.m_Cgus)
        {
            owns.push_back(cgu.m_Fns.size());
        }
        for (size_t c = 0; c < result.m_Cgus.size(); ++c)
        {
            auto& cgu = result.m_Cgus[c];
            std::vector<size_t> roots;
            std::unordered_set<std::string, StringHash, std::equal_to<>> seenNominals;
            std::unordered_set<size_t> replayedUnits;
            for (size_t i = 0; i < owns[c]; ++i)
            {
                const auto [k_Unit, k_Function] = cgu.m_Fns[i];
                CollectGenericDestructorsForFn(program, *k_Function, k_Unit, plan.m_Reach, replay, instantiator,
                                               seenNominals, roots);
                if (instantiator.Bailed())
                {
                    return;
                }
                if (k_Function->m_SummarySkipped)
                {
                    const auto k_PlaceCalls = [&](std::span<const ReachabilityReplay::Call> calls)
                    {
                        for (const auto& call : calls)
                        {
                            if (call && call->m_Generic && !call->m_Generic->m_Builtin)
                            {
                                roots.push_back(instantiator.Instantiate(call, call->m_Generic->m_Span, k_Unit));
                                if (instantiator.Bailed())
                                {
                                    return;
                                }
                            }
                        }
                    };
                    k_PlaceCalls(replay.FunctionCalls(*k_Function));
                    if (instantiator.Bailed())
                    {
                        return;
                    }
                    if (k_Unit < replay.m_ByUnit.size() && replayedUnits.insert(k_Unit).second)
                    {
                        k_PlaceCalls(replay.m_ByUnit[k_Unit]);
                        if (instantiator.Bailed())
                        {
                            return;
                        }
                    }
                }
                else if (k_Function->m_Body)
                {
                    auto visit = [&](const Expr& e)
                    {
                        if (instantiator.Bailed())
                        {
                            return;
                        }
                        if (e.m_InstanceCall && !e.m_InstanceCall->m_Generic->m_Builtin)
                        {
                            roots.push_back(instantiator.Instantiate(e.m_InstanceCall, e.m_Span, k_Unit));
                            if (instantiator.Bailed())
                            {
                                return;
                            }
                        }
                        if (e.m_DynSlotCalls)
                        {
                            for (const auto& call : *e.m_DynSlotCalls)
                            {
                                if (call)
                                {
                                    roots.push_back(instantiator.Instantiate(call, e.m_Span, k_Unit));
                                    if (instantiator.Bailed())
                                    {
                                        return;
                                    }
                                }
                            }
                        }
                    };
                    WalkStmt(*k_Function->m_Body, visit);
                    if (instantiator.Bailed())
                    {
                        return;
                    }
                }
            }

            PlaceRoots(result, cgu, instantiator, roots,
                       [&](size_t index)
                       {
                           if (instantiator.Bailed())
                           {
                               return;
                           }
                           CollectGenericDestructorsForFn(program, *result.m_Instances[index],
                                                          result.m_InstanceUnits[index], plan.m_Reach, replay,
                                                          instantiator, seenNominals, roots);
                       });
            if (instantiator.Bailed())
            {
                return;
            }
        }
        FinishPlacement(program, instantiator, result);
        check(program, instantiator, result, borrowWork);
    };
    if (program.m_Units.empty())
    {
        k_Finalize();
    }
    else
    {
        const MergeDiagnosticsGuard k_Guard(*program.m_Units[0]->m_Source, program.m_Units);
        k_Finalize();
    }
}

auto InstanceRecheckForced() -> bool
{
    return !RecheckMode().empty();
}

} // namespace Agni
