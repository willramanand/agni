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

void SummaryObservation::record(const Function& function, BodyEffects effects) {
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
constexpr std::array effect_names{
    "type_instance",    "tuple",          "result_shape",    "dynamic_call",
    "generic_call",     "closure",        "async_operation", "async_poll",
    "operation_poll",   "write_instance", "diagnostic",      "registry",
    "borrow_diagnostic"};
static_assert(effect_names.size() ==
              static_cast<size_t>(SummaryEffect::kCount));

using Histogram = std::map<std::string_view, uint64_t>;
void count_effects(Histogram& counts, const BodyEffects& effects) {
  for (size_t i = 0; i < effect_names.size(); ++i) {
    if (effects.kinds.test(i)) {
      ++counts[effect_names[i]];
    }
  }
}
std::string histogram_json(const Histogram& counts) {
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

  void count(const SummaryObservation& observed) {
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
        count_effects(fns_by_effect, entry.second);
        combined.kinds |= entry.second.kinds;
      }
      count_effects(units_by_effect, combined);
    }
  }
  std::string json() const {
    return "{\"lookup\":" + histogram_json(lookup) +
           ",\"collection\":" + histogram_json(collection) +
           ",\"excluded_fns\":" + histogram_json(excluded) +
           ",\"units_tainted\":" + std::to_string(units) +
           ",\"fns_tainted\":" + std::to_string(functions) +
           ",\"units_by_effect\":" + histogram_json(units_by_effect) +
           ",\"fns_by_effect\":" + histogram_json(fns_by_effect) + "}";
  }
};
}  // namespace

SummaryReport BodySummaries::report(const Program& program,
                                    bool explain) const {
  SummaryCounts user, standard;
  SummaryReport result;
  for (size_t i = 0; i < observations.size(); ++i) {
    const auto& observed = observations[i];
    const auto& unit = *program.units[i];
    (unit.shipped_std ? standard : user).count(observed);
    if (explain) {
      auto& line = result.explanation;
      line += "[cache] summary " + unit.module.name + " lookup=";
      line += observed.lookup;
      line += " collection=";
      line += observed.collection;
      if (observed.first != SummaryEffect::kCount) {
        line += " first_effect=";
        line += effect_names[static_cast<size_t>(observed.first)];
        line += " function=" + observed.first_function;
      }
      line += '\n';
    }
  }
  result.units_tainted = user.units + standard.units;
  result.fns_tainted = user.functions + standard.functions;
  result.json =
      "{\"user\":" + user.json() + ",\"std\":" + standard.json() + "}";
  return result;
}

}  // namespace crux
