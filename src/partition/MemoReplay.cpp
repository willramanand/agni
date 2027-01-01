#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <memory>
#include <optional>
#include <ratio>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "diagnostics/Diagnostic.hpp"
#include "model/Arena.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/TypeEncoding.hpp"
#include "model/Unit.hpp"
#include "partition/CodegenUnits.hpp"
#include "partition/ExpandedAsync.hpp"
#include "partition/InstanceCounters.hpp"
#include "partition/InstanceMemo.hpp"
#include "partition/Instantiator.hpp"
#include "partition/Memo.hpp"
#include "partition/MemoTemplate.hpp"
#include "partition/MemoWorkers.hpp"
#include "partition/Partition.hpp"
#include "platform/Environment.hpp"
#include "source/SourceFile.hpp"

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

// Index only the units referenced by replay. Link names must resolve to
// the exact declaring unit in the memo, including synthesized async polls.
class TemplateLookup
{
public:
    TemplateLookup(const Program& program, size_t count) : m_Program(program), m_Indexed(program.m_Units.size(), 0)
    {
        m_ByLink.reserve(count + 16);
    }
    auto Find(size_t u, std::string_view linkName) -> const Function*
    {
        if (u >= m_Indexed.size())
        {
            return nullptr;
        }
        if (!m_Indexed[u])
        {
            m_Indexed[u] = 1;
            const auto& mod = m_Program.m_Units[u]->m_Module;
            for (const auto& f : mod.m_Functions)
            {
                if (!f.m_Generics.empty())
                {
                    m_ByLink.emplace(f.m_LinkName, std::pair{u, &f});
                }
            }
            for (const auto& fp : mod.m_SynthesizedMethods)
            {
                if (!fp->m_Generics.empty())
                {
                    m_ByLink.emplace(fp->m_LinkName, std::pair{u, fp.get()});
                    if (fp->m_AsyncPoll)
                    {
                        m_ByLink.emplace(fp->m_AsyncPoll->m_LinkName, std::pair{u, fp->m_AsyncPoll});
                    }
                }
            }
        }
        const auto k_It = m_ByLink.find(linkName);
        return (k_It != m_ByLink.end() && k_It->second.first == u) ? k_It->second.second : nullptr;
    }

private:
    const Program& m_Program;
    std::vector<uint8_t> m_Indexed;
    std::unordered_map<std::string_view, std::pair<size_t, const Function*>> m_ByLink;
};

auto RestoreDeclarations(const Program& program, const PartitionMemo& memo, Partition& result) -> bool
{
    const size_t k_NUnits = program.m_Units.size();
    for (const auto& name : memo.m_ExportedFns)
    {
        const auto k_Fit = result.m_Functions.find(name);
        if (k_Fit == result.m_Functions.end())
        {
            return false;
        }
        result.m_Exported.insert(k_Fit->second);
    }

    result.m_ReachedExternFunctions.reserve(memo.m_ReachedExternFunctions.size());
    for (const auto& ref : memo.m_ReachedExternFunctions)
    {
        if (ref.m_Unit >= k_NUnits)
        {
            return false;
        }
        const Function* found = nullptr;
        for (const auto& f : program.m_Units[ref.m_Unit]->m_Module.m_Functions)
        {
            if (f.m_CAbi == Function::CAbi::Extern && f.m_LinkName == ref.m_LinkName)
            {
                found = &f;
                break;
            }
        }
        if (!found)
        {
            return false;
        }
        result.m_ReachedExternFunctions.emplace_back(ref.m_Unit, found);
    }

    result.m_ReachedExternGlobals.reserve(memo.m_ReachedExternGlobals.size());
    for (const auto& ref : memo.m_ReachedExternGlobals)
    {
        if (ref.m_Unit >= k_NUnits)
        {
            return false;
        }
        const GlobalDeclaration* found = nullptr;
        for (const auto& g : program.m_Units[ref.m_Unit]->m_Module.m_Globals)
        {
            if (g.m_CExtern && (g.m_LinkName.empty() ? g.m_Name : g.m_LinkName) == ref.m_LinkName)
            {
                found = &g;
                break;
            }
        }
        if (!found)
        {
            return false;
        }
        result.m_ReachedExternGlobals.emplace_back(ref.m_Unit, found);
    }

    return true;
}

auto RestoreUnits(const Program& program, const PartitionMemo& memo, Partition& result, TemplateLookup& templates)
    -> bool
{
    const size_t k_NUnits = program.m_Units.size();
    if (result.m_CrossUnitInline)
    {
        result.m_UnitBuckets.assign(k_NUnits, 1);
        result.m_UnitOrigins.resize(k_NUnits, CopyOrigin::Root);
        for (size_t u = 0; u < k_NUnits; ++u)
        {
            const auto& unit = *program.m_Units[u];
            result.m_UnitOrigins[u] = unit.m_ShippedStd                        ? CopyOrigin::Standard
                                      : SamePackage(unit, *program.m_Units[0]) ? CopyOrigin::Root
                                                                               : CopyOrigin::Dependency;
        }

        IndexPlacedInstances(result);
    }

    result.m_Cgus.reserve(memo.m_Cgus.size());
    for (const auto& mc : memo.m_Cgus)
    {
        if (k_NUnits > 0 && mc.m_Unit >= k_NUnits)
        {
            return false;
        }
        Cgu cgu;
        cgu.m_Unit = mc.m_Unit;
        cgu.m_Bucket = mc.m_Bucket;
        cgu.m_Buckets = mc.m_Buckets;
        cgu.m_Entry = mc.m_Entry;
        cgu.m_WholeProgram = mc.m_WholeProgram;
        cgu.m_Statics = mc.m_Statics;
        cgu.m_Instances = mc.m_Instances;
        cgu.m_StdInstances = mc.m_StdInstances;
        if (result.m_CrossUnitInline && !cgu.m_Instances && cgu.m_Unit < result.m_UnitBuckets.size())
        {
            result.m_UnitBuckets[cgu.m_Unit] = std::max<size_t>(1, mc.m_Buckets);
        }
        cgu.m_Fns.reserve(mc.m_NonGenericFns.size() + mc.m_PlacedInstances.size());
        for (const auto& fnRef : mc.m_NonGenericFns)
        {
            if (fnRef.m_Unit >= k_NUnits)
            {
                return false;
            }
            const auto k_Fit = result.m_Functions.find(fnRef.m_LinkName);
            if (k_Fit == result.m_Functions.end())
            {
                return false;
            }
            cgu.m_Fns.push_back({fnRef.m_Unit, k_Fit->second});
        }
        for (const uint32_t k_Idx : mc.m_PlacedInstances)
        {
            if (k_Idx >= result.m_Instances.size())
            {
                return false;
            }
            cgu.m_Fns.push_back({result.m_InstanceUnits[k_Idx], result.m_Instances[k_Idx].get()});
        }
        cgu.m_Providers.reserve(mc.m_Providers.size());
        for (const uint32_t k_P : mc.m_Providers)
        {
            if (k_P >= k_NUnits)
            {
                return false;
            }
            cgu.m_Providers.push_back(k_P);
        }
        cgu.m_GenericProviders.reserve(mc.m_GenericProviders.size());
        for (const auto& gp : mc.m_GenericProviders)
        {
            const Function* tmpl = templates.Find(gp.m_Unit, gp.m_LinkName);
            if (!tmpl)
            {
                return false;
            }
            cgu.m_GenericProviders.emplace_back(gp.m_Unit, tmpl);
        }
        cgu.m_LayoutTypes = mc.m_LayoutTypes;
        result.m_Cgus.push_back(std::move(cgu));
    }

    result.m_InstancesPlaced = static_cast<size_t>(memo.m_InstancesPlaced);
    result.m_ReachabilityPruned = memo.m_ReachabilityPruned;
    result.m_InstanceVerdictHits = result.m_Instances.size();
    result.m_InstanceVerdictMisses = 0;
    uint64_t asyncPollCount = 0;
    for (const auto& instSpec : memo.m_Instances)
    {
        if (instSpec.m_IsAsyncPoll)
        {
            ++asyncPollCount;
        }
    }
    result.m_SpecStats.m_PartitionMemoReuses = result.m_Instances.size();
    result.m_SpecStats.m_ReachableInstances =
        result.m_Instances.size() >= asyncPollCount ? result.m_Instances.size() - asyncPollCount : 0;
    result.m_SpecStats.m_AsyncPollHelpers = asyncPollCount;
    result.m_SpecStats.m_VerdictCacheReuses = 0;

    return true;
}

// Resolve arguments and stage body work on the caller thread. The async
// constructor creates its poll eagerly, preserving the recorded index.
struct ReplayPreparation
{
    std::unordered_map<const Function*, MemoTemplate> m_TmplMeta;
    std::unordered_map<const void*, std::unordered_set<std::string_view>> m_WarmedSingle;
    std::unordered_map<std::string_view, Type> m_DecodedArgCache;
    double m_DecodeMs = 0.0, m_CreateMs = 0.0;

    auto Prepare(Program& program, const PartitionMemo& memo, Partition& result, TemplateLookup& templates,
                 Instantiator& instantiator, InstanceCounters counters, MemoBodyJobs& jobs, bool traceMat) -> bool
    {
        const size_t k_K = memo.m_Instances.size();
        const size_t k_NUnits = program.m_Units.size();
        const auto k_GetTmplMeta = [&](const Function& tmpl) -> const MemoTemplate&
        {
            if (const auto k_It = m_TmplMeta.find(&tmpl); k_It != m_TmplMeta.end())
            {
                return k_It->second;
            }
            return m_TmplMeta.emplace(&tmpl, AnalyzeMemoTemplate(instantiator, tmpl)).first->second;
        };
        size_t userWork = 0;
        size_t stdWork = 0;
        for (size_t i = 0; i < k_K; ++i)
        {
            const auto& spec = memo.m_Instances[i];
            if (spec.m_Unit >= k_NUnits)
            {
                return false;
            }
            result.m_InstanceLayoutTypes[i] = spec.m_LayoutTypes;
            if (spec.m_IsAsyncPoll)
            {
                if (result.m_Instances.size() <= i || !result.m_Instances[i] ||
                    result.m_Instances[i]->m_LinkName != spec.m_LinkName)
                {
                    return false;
                }
                continue;
            }
            const auto k_Dt0 = traceMat ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
            const Function* tmpl = templates.Find(spec.m_Unit, spec.m_TemplateLinkName);
            if (!tmpl || tmpl->m_Generics.size() != spec.m_EncodedArgs.size())
            {
                return false;
            }
            std::vector<Type> args;
            args.reserve(spec.m_EncodedArgs.size());
            for (const auto& enc : spec.m_EncodedArgs)
            {
                if (const auto k_Cit = m_DecodedArgCache.find(enc); k_Cit != m_DecodedArgCache.end())
                {
                    args.push_back(k_Cit->second);
                    continue;
                }
                auto decoded = DecodeMemoType(program, enc);
                if (!decoded)
                {
                    return false;
                }
                m_DecodedArgCache.emplace(enc, *decoded);
                args.push_back(std::move(*decoded));
            }
            const auto k_Dt1 = traceMat ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
            if (tmpl->m_AsyncFunction)
            {
                const auto k_Created = instantiator.CreateMemoized(tmpl, std::move(args), spec.m_Unit, spec.m_LinkName);
                if (!k_Created || *k_Created != i)
                {
                    return false;
                }
            }
            else
            {
                if (program.m_Units[spec.m_Unit]->m_ShippedStd)
                {
                    ++stdWork;
                }
                else
                {
                    ++userWork;
                }
                const auto& meta = k_GetTmplMeta(*tmpl);
                if (meta.m_Parallel && !meta.m_ParamTypes.empty())
                {
                    instantiator.PrewarmMemoTypes(*tmpl, args, spec.m_Unit, meta.m_ParamTypes, spec.m_EncodedArgs,
                                                  m_WarmedSingle);
                    if (instantiator.Bailed())
                    {
                        return false;
                    }
                }
                result.m_Instances.push_back(nullptr);
                result.m_InstanceUnits.push_back(spec.m_Unit);
                auto& dst = meta.m_Parallel ? jobs.m_Parallel : jobs.m_Serial;
                dst.push_back({i, tmpl, std::move(args), spec.m_Unit, spec.m_LinkName, meta.m_NextSym});
            }
            const auto k_Dt2 = traceMat ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
            if (traceMat)
            {
                m_DecodeMs += std::chrono::duration<double, std::milli>(k_Dt1 - k_Dt0).count();
                m_CreateMs += std::chrono::duration<double, std::milli>(k_Dt2 - k_Dt1).count();
            }
        }
        counters.RecordReplay(userWork, stdWork);

        return result.m_Instances.size() == k_K;
    }
};
} // namespace

auto MaterializePartitionMemo(Program& program, const PartitionMemo& memo, Partition& result, InstanceCounters counters)
    -> bool
{
    const size_t k_NUnits = program.m_Units.size();
    if (memo.m_UnitPlacements.size() != k_NUnits || memo.m_InstancesOwned != result.m_InstancesOwned ||
        memo.m_CrossUnitInline != result.m_CrossUnitInline)
    {
        return false;
    }

    TemplateLookup templates(program, memo.m_Instances.size());
    if (!RestoreDeclarations(program, memo, result))
    {
        return false;
    }
    bool materialized = false;
    const auto k_RunMaterialize = [&]
    {
        const AstArenaScope k_ArenaScope(EnsureArena(result).get());
        Instantiator instantiator(program, result, counters, Instantiator::Mode::Replay);
        for (const auto& inst : memo.m_Instances)
        {
            if (inst.m_IsAsyncPoll)
            {
                instantiator.SetHasGenericFrames(true);
                break;
            }
        }

        std::unordered_map<const Function*, const Function*> expandedAsyncPolls;
        for (const auto& ref : memo.m_ConstForFns)
        {
            if (ref.m_Unit >= k_NUnits)
            {
                return;
            }
            const auto k_Fit = result.m_Functions.find(ref.m_LinkName);
            if (k_Fit == result.m_Functions.end() || !k_Fit->second->m_Body)
            {
                return;
            }
            const Function* orig = k_Fit->second;
            if (orig->m_AsyncBody)
            {
                continue;
            }
            const Function* exp = instantiator.ExpandConcrete(*orig, ref.m_Unit);
            if (instantiator.Bailed())
            {
                return;
            }
            if (Function* mutExp = FindMutableExpanded(result, *orig, exp);
                mutExp && (orig->m_AsyncFunction || orig->m_AsyncOp || orig->m_AsyncPoll))
            {
                if (const Function* expPoll = RebindExpandedAsyncPoll(result, *orig, *mutExp, ref.m_Unit);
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
                result.m_FunctionUnits.emplace(exp, ref.m_Unit);
            }
        }

        const auto k_TraceEnv = TryEnvironmentValue("AGNI_INTERNAL_TRACE_PARTITION_MEMO");
        const bool k_TraceMat = k_TraceEnv && *k_TraceEnv == "1";
        const size_t k_K = memo.m_Instances.size();
        const auto k_Mt0 = k_TraceMat ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
        result.m_Instances.reserve(k_K);
        result.m_InstanceUnits.reserve(k_K);
        result.m_InstanceLayoutTypes.resize(k_K);
        MemoBodyJobs jobs;
        jobs.m_Parallel.reserve(k_K);

        ReplayPreparation prep;
        if (!prep.Prepare(program, memo, result, templates, instantiator, counters, jobs, k_TraceMat))
        {
            return;
        }
        const auto k_Mt1 = k_TraceMat ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
        const size_t k_ParWorkers = jobs.RunParallel(program, result, instantiator, k_TraceMat);
        if (instantiator.Bailed())
        {
            return;
        }
        const auto k_MtPar = k_TraceMat ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
        jobs.RunSerial(result, instantiator);
        if (instantiator.Bailed())
        {
            return;
        }
        const auto k_MtSer = k_TraceMat ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
        instantiator.FinishFrameLayouts();
        result.m_Functions.reserve(result.m_Functions.size() + result.m_Instances.size());
        for (const auto& f : result.m_Instances)
        {
            result.m_Functions.emplace(f->m_LinkName, f.get());
        }
        const auto k_Mt2 = k_TraceMat ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
        if (k_TraceMat)
        {
            prep.m_CreateMs += std::chrono::duration<double, std::milli>(k_Mt2 - k_Mt1).count();
        }

        if (!RestoreUnits(program, memo, result, templates))
        {
            return;
        }
        ReplacePollInCgus(result, expandedAsyncPolls);
        const auto k_Mt3 = k_TraceMat ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
        if (k_TraceMat)
        {
            const auto k_Ms = [](auto a, auto b)
            {
                return std::chrono::duration<double, std::milli>(b - a).count();
            };
            std::cerr << "[partition-memo-mat] init=" << k_Ms(k_Mt0, k_Mt0) << " decode=" << prep.m_DecodeMs
                      << " create=" << prep.m_CreateMs << " par_ms=" << k_Ms(k_Mt1, k_MtPar)
                      << " ser_ms=" << k_Ms(k_MtPar, k_MtSer) << " fn_map=" << k_Ms(k_MtSer, k_Mt2)
                      << " cgus=" << k_Ms(k_Mt2, k_Mt3) << " par=" << jobs.m_Parallel.size()
                      << " ser=" << jobs.m_Serial.size() << " workers=" << k_ParWorkers << "\n";
        }
        materialized = true;
    };

    if (program.m_Units.empty())
    {
        k_RunMaterialize();
    }
    else
    {
        const MergeDiagnosticsGuard k_Guard(*program.m_Units[0]->m_Source, program.m_Units);
        k_RunMaterialize();
    }
    return materialized;
}

} // namespace Agni
