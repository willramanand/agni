#include "model/body_effects.h"

#include <algorithm>
#include <cstddef>
#include <string>
#include <string_view>

namespace crux {

namespace {
bool replayable_effect_kind(SummaryEffect kind) {
  return static_cast<size_t>(kind) <=
         static_cast<size_t>(SummaryEffect::WriteInstance);
}

bool valid_effect_string(std::string_view value) {
  if (value.size() > summary_effect_str_limit) {
    return false;
  }
  size_t depth = 0;
  for (size_t i = 0; i < value.size(); ++i) {
    const char c = value[i];
    if (c == '\0' || c == '\n' || c == '\r') {
      return false;
    }
    if (c == '(' || c == '[' || c == '{' || c == '<') {
      if (++depth > summary_effect_depth_limit) {
        return false;
      }
    } else if (c == ')' || c == ']' || c == '}' ||
               (c == '>' && (i == 0 || value[i - 1] != '-'))) {
      if (depth == 0) {
        return false;
      }
      --depth;
    }
  }
  return depth == 0;
}

}  // namespace
bool validate_recorded_effect(const RecordedEffect& effect) {
  if (!replayable_effect_kind(effect.kind) ||
      effect.args.size() > summary_effect_arg_limit ||
      !valid_effect_string(effect.primary) ||
      !valid_effect_string(effect.member)) {
    return false;
  }
  return std::all_of(
      effect.args.begin(), effect.args.end(),
      [](const std::string& arg) { return valid_effect_string(arg); });
}

}  // namespace crux
