#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/Program.hpp"
#include "model/TypeEncoding.hpp"
#include "partition/InstanceMemo.hpp"
#include "partition/InstancePlan.hpp"
#include "partition/Instantiator.hpp"
#include "partition/Memo.hpp"
#include "partition/Partition.hpp"
#include "partition/Reachability.hpp"

namespace Agni
{

auto CapturePartitionMemo(const Program& program, const Partition& result, const ReachablePlan& plan,
                          PartitionMemo& memo) -> bool
{
    memo.m_InstancesOwned = result.m_InstancesOwned;
    memo.m_CrossUnitInline = result.m_CrossUnitInline;
    memo.m_ReachabilityPruned = result.m_ReachabilityPruned;
    memo.m_InstancesPlaced = result.m_InstancesPlaced;

    memo.m_ExportedFns.clear();
    memo.m_ExportedFns.reserve(result.m_Exported.size());
    for (const Function* fn : result.m_Exported)
    {
        if (fn && !fn->m_LinkName.empty())
        {
            memo.m_ExportedFns.emplace_back(fn->m_LinkName);
        }
    }
    std::sort(memo.m_ExportedFns.begin(), memo.m_ExportedFns.end());

    memo.m_ReachedExternFunctions.clear();
    memo.m_ReachedExternFunctions.reserve(result.m_ReachedExternFunctions.size());
    for (const auto& [k_U, k_Fn] : result.m_ReachedExternFunctions)
    {
        if (!k_Fn || k_Fn->m_LinkName.empty() || k_U >= program.m_Units.size())
        {
            return false;
        }
        memo.m_ReachedExternFunctions.push_back({static_cast<uint32_t>(k_U), k_Fn->m_LinkName});
    }

    memo.m_ReachedExternGlobals.clear();
    memo.m_ReachedExternGlobals.reserve(result.m_ReachedExternGlobals.size());
    for (const auto& [k_U, k_G] : result.m_ReachedExternGlobals)
    {
        if (!k_G || k_U >= program.m_Units.size())
        {
            return false;
        }
        const std::string k_Name = k_G->m_LinkName.empty() ? k_G->m_Name : k_G->m_LinkName;
        if (k_Name.empty())
        {
            return false;
        }
        memo.m_ReachedExternGlobals.push_back({static_cast<uint32_t>(k_U), k_Name});
    }

    memo.m_ConstForFns.clear();
    {
        std::unordered_map<const Function*, size_t> expandedUnitOf;
        for (size_t i = 0; i < result.m_ExpandedFunctions.size(); ++i)
        {
            if (i < result.m_ExpandedUnits.size())
            {
                expandedUnitOf.emplace(result.m_ExpandedFunctions[i].get(), result.m_ExpandedUnits[i]);
            }
        }
        for (const auto& [k_Orig, k_Exp] : plan.m_Reach.m_ExpandedNonGeneric)
        {
            if (!k_Orig || !k_Exp || k_Orig->m_LinkName.empty())
            {
                continue;
            }
            const auto k_Uit = expandedUnitOf.find(k_Exp);
            if (k_Uit == expandedUnitOf.end())
            {
                continue;
            }
            memo.m_ConstForFns.push_back({static_cast<uint32_t>(k_Uit->second), k_Orig->m_LinkName});
        }
        std::sort(memo.m_ConstForFns.begin(), memo.m_ConstForFns.end(),
                  [](const MemoFnRef& a, const MemoFnRef& b)
                  {
                      if (a.m_Unit != b.m_Unit)
                      {
                          return a.m_Unit < b.m_Unit;
                      }
                      return a.m_LinkName < b.m_LinkName;
                  });
    }

    const Instantiator* inst = plan.m_Instantiator.get();
    if (!result.m_Instances.empty() && !inst)
    {
        return false;
    }

    std::unordered_map<const Function*, uint32_t> instIndexOf;
    instIndexOf.reserve(result.m_Instances.size());
    memo.m_Instances.clear();
    memo.m_Instances.reserve(result.m_Instances.size());
    for (size_t i = 0; i < result.m_Instances.size(); ++i)
    {
        const auto& fn = result.m_Instances[i];
        if (!fn || !inst || i >= result.m_InstanceUnits.size() || i >= inst->m_Templates.size() ||
            i >= inst->m_ArgsOf.size() || !inst->m_Templates[i])
        {
            return false;
        }
        instIndexOf.emplace(fn.get(), static_cast<uint32_t>(i));
        MemoInstanceSpec spec;
        spec.m_Unit = static_cast<uint32_t>(result.m_InstanceUnits[i]);
        spec.m_IsAsyncPoll = fn->m_AsyncBody != nullptr;
        spec.m_TemplateLinkName = inst->m_Templates[i]->m_LinkName;
        spec.m_LinkName = fn->m_LinkName;
        spec.m_EncodedArgs.reserve(inst->m_ArgsOf[i].size());
        for (const auto& arg : inst->m_ArgsOf[i])
        {
            auto enc = EncodeMemoType(program, arg);
            if (enc.empty())
            {
                return false;
            }
            spec.m_EncodedArgs.push_back(std::move(enc));
        }
        if (i < result.m_InstanceLayoutTypes.size())
        {
            spec.m_LayoutTypes = result.m_InstanceLayoutTypes[i];
        }
        memo.m_Instances.push_back(std::move(spec));
    }

    memo.m_Cgus.clear();
    memo.m_Cgus.reserve(result.m_Cgus.size());
    for (const auto& cgu : result.m_Cgus)
    {
        MemoCguSpec mc;
        mc.m_Unit = static_cast<uint32_t>(cgu.m_Unit);
        mc.m_Bucket = static_cast<uint32_t>(cgu.m_Bucket);
        mc.m_Buckets = static_cast<uint32_t>(cgu.m_Buckets);
        mc.m_Entry = cgu.m_Entry;
        mc.m_WholeProgram = cgu.m_WholeProgram;
        mc.m_Statics = cgu.m_Statics;
        mc.m_Instances = cgu.m_Instances;
        mc.m_StdInstances = cgu.m_StdInstances;
        for (const auto& cf : cgu.m_Fns)
        {
            if (!cf.m_Function || cf.m_Function->m_LinkName.empty())
            {
                return false;
            }
            if (cf.m_Function->m_Instance)
            {
                const auto k_It = instIndexOf.find(cf.m_Function);
                if (k_It == instIndexOf.end())
                {
                    return false;
                }
                mc.m_PlacedInstances.push_back(k_It->second);
            }
            else
            {
                mc.m_NonGenericFns.push_back({static_cast<uint32_t>(cf.m_Unit), cf.m_Function->m_LinkName});
            }
        }
        mc.m_Providers.reserve(cgu.m_Providers.size());
        for (const size_t k_Pv : cgu.m_Providers)
        {
            mc.m_Providers.push_back(static_cast<uint32_t>(k_Pv));
        }
        mc.m_GenericProviders.reserve(cgu.m_GenericProviders.size());
        for (const auto& [k_Gu, k_Tmpl] : cgu.m_GenericProviders)
        {
            if (!k_Tmpl || k_Tmpl->m_LinkName.empty())
            {
                return false;
            }
            mc.m_GenericProviders.push_back({static_cast<uint32_t>(k_Gu), k_Tmpl->m_LinkName});
        }
        mc.m_LayoutTypes = cgu.m_LayoutTypes;
        memo.m_Cgus.push_back(std::move(mc));
    }
    return true;
}

} // namespace Agni
