#include "model/BodyEffects.hpp"

#include <algorithm>
#include <cstddef>
#include <string>
#include <string_view>

namespace Agni {

namespace {
bool ReplayableEffectKind(SummaryEffect kind) {
  return static_cast<size_t>(kind) <=
         static_cast<size_t>(SummaryEffect::kWriteInstance);
}

bool ValidEffectString(std::string_view value) {
  if (value.size() > kSummaryEffectStrLimit) {
    return false;
  }
  size_t depth = 0;
  for (size_t i = 0; i < value.size(); ++i) {
    const char c = value[i];
    if (c == '\0' || c == '\n' || c == '\r') {
      return false;
    }
    if (c == '(' || c == '[' || c == '{' || c == '<') {
      if (++depth > kSummaryEffectDepthLimit) {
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
bool ValidateRecordedEffect(const RecordedEffect& effect) {
  if (!ReplayableEffectKind(effect.kind) ||
      effect.args.size() > kSummaryEffectArgLimit ||
      !ValidEffectString(effect.primary) || !ValidEffectString(effect.member)) {
    return false;
  }
  return std::all_of(
      effect.args.begin(), effect.args.end(),
      [](const std::string& arg) { return ValidEffectString(arg); });
}

}  // namespace Agni
