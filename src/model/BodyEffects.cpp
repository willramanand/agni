#include "model/BodyEffects.hpp"

#include <algorithm>
#include <cstddef>
#include <string>
#include <string_view>

namespace Agni
{

namespace
{
auto ReplayableEffectKind(SummaryEffect kind) -> bool
{
    return static_cast<size_t>(kind) <= static_cast<size_t>(SummaryEffect::WriteInstance);
}

auto ValidEffectString(std::string_view value) -> bool
{
    if (value.size() > k_SummaryEffectStrLimit)
    {
        return false;
    }
    size_t depth = 0;
    for (size_t i = 0; i < value.size(); ++i)
    {
        const char k_C = value[i];
        if (k_C == '\0' || k_C == '\n' || k_C == '\r')
        {
            return false;
        }
        if (k_C == '(' || k_C == '[' || k_C == '{' || k_C == '<')
        {
            if (++depth > k_SummaryEffectDepthLimit)
            {
                return false;
            }
        }
        else if (k_C == ')' || k_C == ']' || k_C == '}' || (k_C == '>' && (i == 0 || value[i - 1] != '-')))
        {
            if (depth == 0)
            {
                return false;
            }
            --depth;
        }
    }
    return depth == 0;
}

} // namespace
auto ValidateRecordedEffect(const RecordedEffect& effect) -> bool
{
    if (!ReplayableEffectKind(effect.m_Kind) || effect.m_Args.size() > k_SummaryEffectArgLimit ||
        !ValidEffectString(effect.m_Primary) || !ValidEffectString(effect.m_Member))
    {
        return false;
    }
    return std::all_of(effect.m_Args.begin(), effect.m_Args.end(),
                       [](const std::string& arg)
                       {
                           return ValidEffectString(arg);
                       });
}

} // namespace Agni
