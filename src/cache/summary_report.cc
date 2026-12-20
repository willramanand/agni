#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <string_view>

#include "cache/summary.h"
#include "model/body_effects.h"
#include "model/function.h"
#include "model/program.h"
#include "model/unit.h"
#include "protocol/json_string.h"

namespace crux {

void SummaryObservation::Record(const Function& function, BodyEffects effects) {
  if (first == SummaryEffect::kCount) {
    first = effects.first;
    first_function = function.name;
  }
  auto& stored = functions[function.link_name];
  if (stored.kinds.none()) {
    stored.first = effects.first;
  }
  stored.kinds |= effects.kinds;
}

namespace {
constexpr std::array kEffectNames{
    "type_instance",    "tuple",          "result_shape",    "dynamic_call",
    "generic_call",     "closure",        "async_operation", "async_poll",
    "operation_poll",   "write_instance", "diagnostic",      "registry",
    "borrow_diagnostic"};
static_assert(kEffectNames.size() ==
              static_cast<size_t>(SummaryEffect::kCount));

using Histogram = std::map<std::string_view, uint64_t>;
void CountEffects(Histogram& counts, const BodyEffects& effects) {
  for (size_t i = 0; i < kEffectNames.size(); ++i) {
    if (effects.kinds.test(i)) {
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
    out += json_string(std::string(name)) + ":" + std::to_string(count);
  }
  return out + "}";
}
struct SummaryCounts {
  uint64_t units = 0;
  uint64_t functions = 0;
  Histogram lookup, collection, excluded, units_by_effect, fns_by_effect;

  void Count(const SummaryObservation& observed) {
    ++lookup[observed.lookup];
    ++collection[observed.collection];
    for (const auto& [reason, n] : observed.excluded) {
      excluded[reason] += n;
    }
    if (!observed.functions.empty()) {
      ++units;
      functions += observed.functions.size();
      BodyEffects combined;
      for (const auto& entry : observed.functions) {
        CountEffects(fns_by_effect, entry.second);
        combined.kinds |= entry.second.kinds;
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
  for (size_t i = 0; i < observations.size(); ++i) {
    const auto& observed = observations[i];
    const auto& unit = *program.units[i];
    (unit.shipped_std ? standard : user).Count(observed);
    if (explain) {
      auto& line = result.explanation;
      line += "[cache] summary " + unit.module.name + " lookup=";
      line += observed.lookup;
      line += " collection=";
      line += observed.collection;
      if (observed.first != SummaryEffect::kCount) {
        line += " first_effect=";
        line += kEffectNames[static_cast<size_t>(observed.first)];
        line += " function=" + observed.first_function;
      }
      line += '\n';
    }
  }
  result.units_tainted = user.units + standard.units;
  result.fns_tainted = user.functions + standard.functions;
  result.json =
      "{\"user\":" + user.Json() + ",\"std\":" + standard.Json() + "}";
  return result;
}

}  // namespace crux
