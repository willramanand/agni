#pragma once

#include <string>
#include <string_view>

#include "model/Function.hpp"
#include "model/Unit.hpp"

namespace Agni
{

inline auto SpelledUnitModuleName(const Unit& unit) -> std::string
{
    std::string declared = unit.m_Module.m_Name;
    const std::string k_Prefix = unit.m_PackageId + '.';
    if (!unit.m_PackageId.empty() && declared.starts_with(k_Prefix))
    {
        declared.erase(0, k_Prefix.size());
    }
    std::string spelled;
    spelled.reserve(declared.size() + 8);
    for (const char k_C : declared)
    {
        if (k_C == '.')
        {
            spelled += "::";
        }
        else
        {
            spelled.push_back(k_C);
        }
    }
    return spelled;
}

inline auto UnitTestMatchesFilter(const Unit& unit, const Function& f, std::string_view filter) -> bool
{
    if (filter.empty())
    {
        return true;
    }
    std::string full = SpelledUnitModuleName(unit);
    full += "::";
    if (!f.m_Test && f.m_Bench)
    {
        full += "bench ";
    }
    full += f.m_TestName;
    return full.find(filter) != std::string::npos;
}

} // namespace Agni
