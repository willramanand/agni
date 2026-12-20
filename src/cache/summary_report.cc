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

namespace Agni {

namespace {
constexpr std::array kEffectNames{
    "type_instance",    "tuple",          "result_shape",    "dynamic_call",
    "generic_call",     "closure",        "async_operation", "async_poll",
    "operation_poll",   "write_instance", "diagnostic",      "registry",
    "borrow_diagnostic"};
static_assert(kEffectNames.size() ==
              static_cast<size_t>(SummaryEffect::Count));

using Histogram = std::map<std::string_view, uint64_t>;
void CountEffects(Histogram& counts, const BodyEffects& effects) {
  for (size_t i = 0; i < kEffectNames.size(); ++i) {
    if (effects.m_Kinds.test(i)) {
      ++counts[kEffectNames[i]];
    }
  }
}
std::string HistogramJson(const Histogram& counts) {
  std::string out = "{";
  for (const auto& [name, count] : counts) {
    if (out.size() > 1) {
      out += ',';
    }
    out += Agni::Support::JsonString(std::string(name)) + ":" + std::to_string(count);
  }
  return out + "}";
}
struct SummaryCounts {
  uint64_t units = 0;
  uint64_t functions = 0;
  Histogram lookup, collection, excluded, units_by_effect, fns_by_effect;

  void Count(const SummaryObservation& observed) {
    ++lookup[observed.m_Lookup];
    ++collection[observed.m_Collection];
    for (const auto& [reason, n] : observed.m_Excluded) {
      excluded[reason] += n;
    }
    if (!observed.m_Functions.empty()) {
      ++units;
      functions += observed.m_Functions.size();
      BodyEffects combined;
      for (const auto& entry : observed.m_Functions) {
        CountEffects(fns_by_effect, entry.second);
        combined.m_Kinds |= entry.second.m_Kinds;
      }
      CountEffects(units_by_effect, combined);
    }
  }
  std::string Json() const {
    return "{\"lookup\":" + HistogramJson(lookup) +
           ",\"collection\":" + HistogramJson(collection) +
           ",\"excluded_fns\":" + HistogramJson(excluded) +
           ",\"units_tainted\":" + std::to_string(units) +
           ",\"fns_tainted\":" + std::to_string(functions) +
           ",\"units_by_effect\":" + HistogramJson(units_by_effect) +
           ",\"fns_by_effect\":" + HistogramJson(fns_by_effect) + "}";
  }
};
}  // namespace

SummaryReport BodySummaries::Report(const Program& program,
                                    bool explain) const {
  SummaryCounts user, standard;
  SummaryReport result;
  for (size_t i = 0; i < m_Observations.size(); ++i) {
    const auto& observed = m_Observations[i];
    const auto& unit = *program.m_Units[i];
    (unit.m_ShippedStd ? standard : user).Count(observed);
    if (explain) {
      auto& line = result.m_Explanation;
      line += "[cache] summary " + unit.m_Module.m_Name + " lookup=";
      line += observed.m_Lookup;
      line += " collection=";
      line += observed.m_Collection;
      if (observed.m_First != SummaryEffect::Count) {
        line += " first_effect=";
        line += kEffectNames[static_cast<size_t>(observed.m_First)];
        line += " function=" + observed.m_FirstFunction;
      }
      line += '\n';
    }
  }
  result.m_UnitsTainted = user.units + standard.units;
  result.m_FnsTainted = user.functions + standard.functions;
  result.m_Json =
      "{\"user\":" + user.Json() + ",\"std\":" + standard.Json() + "}";
  return result;
}

}  // namespace Agni
