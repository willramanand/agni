#pragma once

#include <cstddef>
#include <memory>
#include <unordered_map>

#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "partition/Partition.hpp"

namespace Agni
{

inline auto FindMutableExpanded(Partition& partition, const Function& orig, const Function* exp) -> Function*
{
    if (!exp || exp == &orig)
    {
        return nullptr;
    }
    auto& expanded = partition.m_ExpandedFunctions;
    if (!expanded.empty() && expanded.back().get() == exp)
    {
        return expanded.back().get();
    }
    for (auto it = expanded.rbegin(); it != expanded.rend(); ++it)
    {
        if (it->get() == exp)
        {
            return it->get();
        }
    }
    return nullptr;
}

inline void CopyAsyncMetadata(const Function& orig, Function& mutExp)
{
    mutExp.m_AsyncFunction = orig.m_AsyncFunction;
    mutExp.m_AsyncOp = orig.m_AsyncOp;
    mutExp.m_AsyncPoll = orig.m_AsyncPoll;
    mutExp.m_AsyncBody = orig.m_AsyncBody;
}

inline auto RebindExpandedAsyncPoll(Partition& partition, const Function& orig, Function& mutExp, size_t unitIdx)
    -> const Function*
{
    CopyAsyncMetadata(orig, mutExp);
    if (!orig.m_AsyncOp || !orig.m_AsyncPoll)
    {
        return nullptr;
    }
    if (orig.m_AsyncPoll->m_AsyncBody == &mutExp && mutExp.m_AsyncPoll == orig.m_AsyncPoll)
    {
        return orig.m_AsyncPoll;
    }
    const Function& srcPoll = *orig.m_AsyncPoll;
    auto expPoll = std::make_unique<Function>();
    expPoll->m_Name = srcPoll.m_Name;
    expPoll->m_LinkName = srcPoll.m_LinkName;
    expPoll->m_Annotations = srcPoll.m_Annotations;
    expPoll->m_UserAnnotations = srcPoll.m_UserAnnotations;
    expPoll->m_InlineHint = srcPoll.m_InlineHint;
    expPoll->m_Span = srcPoll.m_Span;
    expPoll->m_PublicSymbol = srcPoll.m_PublicSymbol;
    expPoll->m_Receiver = srcPoll.m_Receiver;
    expPoll->m_MethodType = srcPoll.m_MethodType;
    expPoll->m_Instance = srcPoll.m_Instance;
    expPoll->m_Parameters = srcPoll.m_Parameters;
    expPoll->m_Result = srcPoll.m_Result;
    expPoll->m_AsyncBody = &mutExp;
    Function* pollPtr = expPoll.get();
    mutExp.m_AsyncPoll = pollPtr;
    partition.m_BoundAsyncOps.Record(orig.m_AsyncOp, orig.m_AsyncOp->m_AsyncFn,
                                     [](Structure* target, const Function* previous) noexcept
                                     {
                                         target->m_AsyncFn = previous;
                                     });
    orig.m_AsyncOp->m_AsyncFn = &mutExp;
    partition.m_ExpandedFunctions.push_back(std::move(expPoll));
    partition.m_ExpandedUnits.push_back(unitIdx);
    if (partition.m_Exported.contains(orig.m_AsyncPoll))
    {
        partition.m_Exported.insert(pollPtr);
    }
    if (!pollPtr->m_LinkName.empty())
    {
        partition.m_Functions[pollPtr->m_LinkName] = pollPtr;
    }
    if (partition.m_CrossUnitInline)
    {
        partition.m_FunctionUnits.emplace(pollPtr, unitIdx);
    }
    return pollPtr;
}

inline void ReplacePollInCgus(Partition& partition, const std::unordered_map<const Function*, const Function*>& pollMap)
{
    if (pollMap.empty())
    {
        return;
    }
    for (auto& cgu : partition.m_Cgus)
    {
        for (auto& entry : cgu.m_Fns)
        {
            if (const auto k_It = pollMap.find(entry.m_Function); k_It != pollMap.end())
            {
                entry.m_Function = k_It->second;
            }
        }
    }
}

} // namespace Agni
