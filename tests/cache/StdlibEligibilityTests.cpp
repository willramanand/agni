#include "cache/StdlibEligibility.hpp"

#include <cstddef>
#include <iostream>
#include <memory>

#include "model/Program.hpp"
#include "model/Unit.hpp"
#include "partition/Partition.hpp"

namespace
{
auto EligibleUnits() -> bool
{
    Agni::Program program;
    for (int i = 0; i < 4; ++i)
    {
        program.m_Units.push_back(std::make_unique<Agni::Unit>());
    }
    // The root cannot be shared even if it carries the shipped flag.
    program.m_Units[0]->m_ShippedStd = true;
    program.m_Units[1]->m_ShippedStd = true;
    program.m_Units[2]->m_ShippedStd = true;
    Agni::Partition partition;
    auto& cgu = partition.m_Cgus.emplace_back();
    const auto k_Eligible = [&]
    {
        return Agni::IsStdCacheEligible(program, partition, 0);
    };
    if (k_Eligible() || Agni::IsStdCacheEligible(program, partition, 1))
    {
        return false;
    }
    cgu.m_Unit = 1;
    if (!k_Eligible())
    {
        return false;
    }
    cgu.m_Entry = true;
    if (k_Eligible())
    {
        return false;
    }
    cgu.m_Entry = false;
    cgu.m_WholeProgram = true;
    if (k_Eligible())
    {
        return false;
    }
    cgu.m_WholeProgram = false;
    cgu.m_Instances = true;
    if (k_Eligible())
    {
        return false;
    }
    cgu.m_StdInstances = true;
    cgu.m_Providers = {2};
    cgu.m_GenericProviders = {{2, nullptr}};
    cgu.m_Fns = {{2, nullptr}};
    if (!k_Eligible())
    {
        return false;
    }
    // Reject the entry unit, a project source and an out-of-bounds index at
    // each point where an otherwise shareable shard can depend on another unit.
    for (const size_t k_Bad : {0U, 3U, 4U})
    {
        cgu.m_Unit = k_Bad;
        if (k_Eligible())
        {
            return false;
        }
        cgu.m_Unit = 1;
        cgu.m_Providers.front() = k_Bad;
        if (k_Eligible())
        {
            return false;
        }
        cgu.m_Providers.front() = 2;
        cgu.m_GenericProviders.front().first = k_Bad;
        if (k_Eligible())
        {
            return false;
        }
        cgu.m_GenericProviders.front().first = 2;
        cgu.m_Fns.front().m_Unit = k_Bad;
        if (k_Eligible())
        {
            return false;
        }
        cgu.m_Fns.front().m_Unit = 2;
    }
    return k_Eligible();
}
} // namespace

auto main() -> int
{
    if (EligibleUnits())
    {
        return 0;
    }
    std::cerr << "stdlib cache eligibility changed\n";
    return 1;
}
