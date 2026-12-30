#include "cache/StdlibEligibility.hpp"

#include <cstddef>

#include "model/Program.hpp"
#include "model/Unit.hpp"
#include "partition/Partition.hpp"

namespace Agni
{

auto IsStdCacheEligible(const Program& program, const Partition& cgus, size_t index) -> bool
{
    if (index >= cgus.m_Cgus.size())
    {
        return false;
    }
    const auto& cgu = cgus.m_Cgus[index];
    if (cgu.m_WholeProgram || cgu.m_Entry || cgu.m_Unit == 0 || cgu.m_Unit >= program.m_Units.size())
    {
        return false;
    }
    if (cgu.m_Instances && !cgu.m_StdInstances)
    {
        return false;
    }
    if (!program.m_Units[cgu.m_Unit]->m_ShippedStd)
    {
        return false;
    }
    for (const size_t k_Provider : cgu.m_Providers)
    {
        if (k_Provider == 0 || k_Provider >= program.m_Units.size() || !program.m_Units[k_Provider]->m_ShippedStd)
        {
            return false;
        }
    }
    if (cgu.m_StdInstances)
    {
        for (const auto& [k_U, k_Unused] : cgu.m_GenericProviders)
        {
            if (k_U == 0 || k_U >= program.m_Units.size() || !program.m_Units[k_U]->m_ShippedStd)
            {
                return false;
            }
        }
        for (const auto& fn : cgu.m_Fns)
        {
            if (fn.m_Unit == 0 || fn.m_Unit >= program.m_Units.size() || !program.m_Units[fn.m_Unit]->m_ShippedStd)
            {
                return false;
            }
        }
    }
    return true;
}

} // namespace Agni
