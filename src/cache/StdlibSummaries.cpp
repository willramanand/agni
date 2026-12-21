#include "cache/StdlibSummaries.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "base/Digest.hpp"
#include "base/Hash.hpp"
#include "cache/DigestBytes.hpp"
#include "cache/Summary.hpp"
#include "cache/SummaryLimits.hpp"
#include "model/Ast.hpp"
#include "model/BodyEffects.hpp"
#include "model/BodySummaries.hpp"
#include "model/BodySummary.hpp"
#include "model/Function.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"
#include "partition/CrossUnit.hpp"
#include "partition/Partition.hpp"
#include "partition/Reachability.hpp"
#include "source/Span.hpp"

namespace Agni
{

using CacheInternal::DigestBytes;
auto CollectStdSummaries(const Program& program, const Partition& cgus, const std::vector<std::string>& inputs,
                         const SummaryCopies* copies) -> SummaryFile
{
    SummaryFile file;
    const auto* summaries = program.m_BodySummaries;
    if (!summaries || summaries->m_StdContext.empty() || inputs.size() != program.m_Units.size() ||
        summaries->m_StdPredict.size() != program.m_Units.size())
    {
        return file;
    }
    std::unordered_set<std::string> seenPredict;
    std::unordered_set<std::string> seenSource;
    for (size_t index = 0; index < program.m_Units.size(); ++index)
    {
        const auto& unitPtr = program.m_Units[index];
        if (!unitPtr->m_ShippedStd || unitPtr->m_SnapshotHydrated || summaries->m_Tainted[index] ||
            inputs[index].size() != k_HashSize)
        {
            continue;
        }
        const Digest k_Pred = summaries->m_StdPredict[index];
        if (!seenPredict.insert(DigestBytes(k_Pred)).second)
        {
            continue;
        }
        UnitSummary unit;
        unit.m_Predict = k_Pred;
        std::copy(inputs[index].begin(), inputs[index].end(), unit.m_Input.begin());
        unit.m_Source = summaries->StdSourceKey(*unitPtr->m_Source);
        if (!seenSource.insert(DigestBytes(unit.m_Source)).second)
        {
            continue;
        }
        const auto& functions = unitPtr->m_Module.m_Functions;
        if (functions.size() > k_SummaryFunctionLimit || file.m_Units.size() >= k_StdCacheMaxSummaryUnits)
        {
            continue;
        }
        bool fits = true;
        for (size_t i = 0; i < functions.size(); ++i)
        {
            const auto& f = functions[i];
            if (!SummaryPlainFunction(f))
            {
                continue;
            }
            if ((copies && copies->Has(&f)) || (cgus.m_CrossUnitInline && CopiedFrom(cgus, f)))
            {
                continue;
            }
            if (f.m_Parameters.size() > k_SummaryParameterLimit || f.m_LinkName.size() > k_SummaryNameLimit ||
                f.m_LinkName.find('\n') != std::string::npos)
            {
                fits = false;
                break;
            }
            SummaryFunction function;
            function.m_Index = static_cast<uint32_t>(i);
            function.m_Name = f.m_LinkName;
            if (std::find(f.m_ReplacesParameters.begin(), f.m_ReplacesParameters.end(), true) !=
                f.m_ReplacesParameters.end())
            {
                function.m_Replaces = f.m_ReplacesParameters;
            }
            Span body{};
            if (f.m_LazyBody.m_End != 0)
            {
                body = f.m_LazyBody;
            }
            else if (f.m_BodyPortable && f.m_Body)
            {
                body = f.m_Body->m_Span;
            }
            if (body.m_Start < body.m_End && body.m_End <= k_SummaryOffsetLimit)
            {
                function.m_BodyStart = static_cast<uint32_t>(body.m_Start);
                function.m_BodyEnd = static_cast<uint32_t>(body.m_End);
            }
            unit.m_Functions.push_back(std::move(function));
        }
        if (copies && index < copies->m_Deps.size())
        {
            for (const size_t k_Dep : copies->m_Deps[index])
            {
                if (k_Dep != index && k_Dep < program.m_Units.size() && program.m_Units[k_Dep]->m_ShippedStd &&
                    k_Dep < summaries->m_StdPredict.size())
                {
                    unit.m_Deps.push_back(summaries->m_StdPredict[k_Dep]);
                }
            }
            std::sort(unit.m_Deps.begin(), unit.m_Deps.end());
            unit.m_Deps.erase(std::unique(unit.m_Deps.begin(), unit.m_Deps.end()), unit.m_Deps.end());
        }
        if (index < summaries->m_Recorded.size())
        {
            const auto& fx = summaries->m_Recorded[index];
            if (fx.size() > k_SummaryEffectLimit || !std::all_of(fx.begin(), fx.end(), ValidateRecordedEffect))
            {
                fits = false;
            }
            else
            {
                unit.m_Effects = fx;
            }
        }
        if (fits)
        {
            file.m_Units.push_back(std::move(unit));
        }
    }
    return file;
}

auto CollectStdSummaryReach(const Program& program, const BodySummaries& summaries,
                            const SummaryReachMap* previousLocal, const SummaryReachMap* previousStd) -> SummaryReachMap
{
    SummaryReachMap out;
    if (summaries.m_StdContext.empty() || summaries.m_StdPredict.size() != program.m_Units.size())
    {
        return out;
    }
    for (size_t index = 0; index < program.m_Units.size(); ++index)
    {
        if (!program.m_Units[index]->m_ShippedStd || program.m_Units[index]->m_SnapshotHydrated ||
            summaries.m_Tainted[index])
        {
            continue;
        }
        const std::string k_StdPbytes = DigestBytes(summaries.m_StdPredict[index]);
        const std::string k_LocalPbytes =
            index < summaries.m_Predict.size() ? DigestBytes(summaries.m_Predict[index]) : std::string();
        const std::unordered_map<std::string, SummaryFunctionReach>* prevLocalUnit = nullptr;
        if (previousLocal && !k_LocalPbytes.empty())
        {
            if (const auto k_It = previousLocal->m_Units.find(k_LocalPbytes); k_It != previousLocal->m_Units.end())
            {
                prevLocalUnit = &k_It->second;
            }
        }
        const std::unordered_map<std::string, SummaryFunctionReach>* prevStdUnit = nullptr;
        if (previousStd)
        {
            if (const auto k_It = previousStd->m_Units.find(k_StdPbytes); k_It != previousStd->m_Units.end())
            {
                prevStdUnit = &k_It->second;
            }
        }
        std::unordered_map<std::string, SummaryFunctionReach> unitEntries;
        bool ok = true;
        for (const auto& f : program.m_Units[index]->m_Module.m_Functions)
        {
            if (!SummaryPlainFunction(f))
            {
                continue;
            }
            if (f.m_LinkName.size() > k_SummaryNameLimit)
            {
                ok = false;
                break;
            }
            if (f.m_SummarySkipped)
            {
                const SummaryFunctionReach* found = nullptr;
                if (prevLocalUnit)
                {
                    if (const auto k_It = prevLocalUnit->find(f.m_LinkName); k_It != prevLocalUnit->end())
                    {
                        found = &k_It->second;
                    }
                }
                if (!found && prevStdUnit)
                {
                    if (const auto k_It = prevStdUnit->find(f.m_LinkName); k_It != prevStdUnit->end())
                    {
                        found = &k_It->second;
                    }
                }
                if (!found)
                {
                    ok = false;
                    break;
                }
                unitEntries.emplace(f.m_LinkName, *found);
            }
            else
            {
                unitEntries.emplace(f.m_LinkName, ExtractFunctionReach(program, f));
            }
        }
        if (ok)
        {
            out.m_Units.emplace(k_StdPbytes, std::move(unitEntries));
        }
    }
    return out;
}

} // namespace Agni
