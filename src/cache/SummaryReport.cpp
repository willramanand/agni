#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <string_view>

#include "model/BodyEffects.hpp"
#include "model/BodySummaries.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"
#include "support/json_escape/JsonEscape.hpp"

namespace Agni
{

namespace
{
constexpr std::array k_EffectNames{"type_instance",    "tuple",          "result_shape",    "dynamic_call",
                                   "generic_call",     "closure",        "async_operation", "async_poll",
                                   "operation_poll",   "write_instance", "diagnostic",      "registry",
                                   "borrow_diagnostic"};
static_assert(k_EffectNames.size() == static_cast<size_t>(SummaryEffect::Count));

using Histogram = std::map<std::string_view, uint64_t>;
void CountEffects(Histogram& counts, const BodyEffects& effects)
{
    for (size_t i = 0; i < k_EffectNames.size(); ++i)
    {
        if (effects.m_Kinds.test(i))
        {
            ++counts[k_EffectNames[i]];
        }
    }
}
auto HistogramJson(const Histogram& counts) -> std::string
{
    std::string out = "{";
    for (const auto& [k_Name, k_Count] : counts)
    {
        if (out.size() > 1)
        {
            out += ',';
        }
        out += Agni::Support::JsonString(std::string(k_Name)) + ":" + std::to_string(k_Count);
    }
    return out + "}";
}
struct SummaryCounts
{
    uint64_t m_Units = 0;
    uint64_t m_Functions = 0;
    Histogram m_Lookup, m_Collection, m_Excluded, m_UnitsByEffect, m_FnsByEffect;

    void Count(const SummaryObservation& observed)
    {
        ++m_Lookup[observed.m_Lookup];
        ++m_Collection[observed.m_Collection];
        for (const auto& [k_Reason, k_N] : observed.m_Excluded)
        {
            m_Excluded[k_Reason] += k_N;
        }
        if (!observed.m_Functions.empty())
        {
            ++m_Units;
            m_Functions += observed.m_Functions.size();
            BodyEffects combined;
            for (const auto& entry : observed.m_Functions)
            {
                CountEffects(m_FnsByEffect, entry.second);
                combined.m_Kinds |= entry.second.m_Kinds;
            }
            CountEffects(m_UnitsByEffect, combined);
        }
    }
    [[nodiscard]]
    auto Json() const -> std::string
    {
        return "{\"lookup\":" + HistogramJson(m_Lookup) + ",\"collection\":" + HistogramJson(m_Collection) +
               ",\"excluded_fns\":" + HistogramJson(m_Excluded) + ",\"units_tainted\":" + std::to_string(m_Units) +
               ",\"fns_tainted\":" + std::to_string(m_Functions) +
               ",\"units_by_effect\":" + HistogramJson(m_UnitsByEffect) +
               ",\"fns_by_effect\":" + HistogramJson(m_FnsByEffect) + "}";
    }
};
} // namespace

auto BodySummaries::Report(const Program& program, bool explain) const -> SummaryReport
{
    SummaryCounts user;
    SummaryCounts standard;
    SummaryReport result;
    for (size_t i = 0; i < m_Observations.size(); ++i)
    {
        const auto& observed = m_Observations[i];
        const auto& unit = *program.m_Units[i];
        (unit.m_ShippedStd ? standard : user).Count(observed);
        if (explain)
        {
            auto& line = result.m_Explanation;
            line += "[cache] summary " + unit.m_Module.m_Name + " lookup=";
            line += observed.m_Lookup;
            line += " collection=";
            line += observed.m_Collection;
            if (observed.m_First != SummaryEffect::Count)
            {
                line += " first_effect=";
                line += k_EffectNames[static_cast<size_t>(observed.m_First)];
                line += " function=" + observed.m_FirstFunction;
            }
            line += '\n';
        }
    }
    result.m_UnitsTainted = user.m_Units + standard.m_Units;
    result.m_FnsTainted = user.m_Functions + standard.m_Functions;
    result.m_Json = "{\"user\":" + user.Json() + ",\"std\":" + standard.Json() + "}";
    return result;
}

} // namespace Agni
