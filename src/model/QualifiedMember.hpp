#pragma once

#include <cstddef>
#include <string>

#include "model/Display.hpp"
#include "model/Function.hpp"
#include "model/Type.hpp"

namespace Agni
{

// IS1 A6: `fn Vec3.Mul<f32>.mul` keeps `Vec3.mul` as its name (receiver +
// method, so `Self` / method_type work) and declares / links as
// `Vec3.Mul<f32>.mul`. The written spelling of an interface qualifier with its
// args (`Mul<f32>`).
inline auto QualifierText(const Type& q) -> std::string
{
    std::string text = DisplayType(q);
    if (q.m_Args && !q.m_Args->empty() && text.find('<') == std::string::npos)
    {
        for (size_t i = 0; i < q.m_Args->size(); ++i)
        {
            text += (i ? ", " : "<") + DisplayType((*q.m_Args)[i].m_Type);
        }
        text += '>';
    }
    return text;
}
inline auto QualifiedMemberName(const Function& f) -> std::string
{
    const auto k_Dot = f.m_Name.rfind('.');
    return f.m_Name.substr(0, k_Dot) + '.' + QualifierText(*f.m_ConformanceQualifier) + f.m_Name.substr(k_Dot);
}

} // namespace Agni
