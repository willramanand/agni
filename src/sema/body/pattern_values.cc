#include "sema/body/pattern_values.h"

#include <algorithm>
#include <string>
#include <vector>

#include "diagnostics/Recovery.hpp"
#include "model/Annotation.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Display.hpp"
#include "model/Type.hpp"
#include "model/WideConstant.hpp"
#include "model/WideDecimal.hpp"
#include "source/SourceFile.hpp"
#include "syntax/Selection.hpp"

namespace Agni {

// H5.4b (D-H5.11): an arm naming a gated variant repeats its conditions (as a
// set of stacked annotations), so the pairing holds in every configuration.
void CheckVariantGate(Source& s, const MatchArm& arm, const Variant& variant) {
  if (variant.target_conditions.empty()) {
    return;
  }
  auto texts = [](const std::vector<TargetPredicate>& conditions) {
    std::vector<std::string> result;
    result.reserve(conditions.size());
    for (const auto& condition : conditions) {
      result.push_back(TargetAnnotationText(condition));
    }
    std::sort(result.begin(), result.end());
    result.erase(std::unique(result.begin(), result.end()), result.end());
    return result;
  };
  const auto wanted = texts(variant.target_conditions);
  if (texts(arm.target_conditions) != wanted) {
    std::string needs;
    for (const auto& text : wanted) {
      needs += (needs.empty() ? "" : " ") + text;
    }
    RecordThreadStop(s, "E0122",
                     "an arm for gated variant '" + variant.name +
                         "' repeats its conditions: " + needs,
                     arm.span);
    return;
  }
}
Wide PatternConstant(const Program& program, Source& s, const Type& type,
                     const Expr& value) {
  if (value.type != type) {
    RecordThreadStop(
        s, "E0102",
        "pattern of type '" + display_diagnostic_type(program, value.type) +
            "' cannot match a '" + display_diagnostic_type(program, type) +
            "' value",
        value.span);
    return Wide{0};
  }
  if (!value.constant) {
    RecordThreadStop(s, "E0102", "a match pattern must be a constant literal",
                     value.span);
    return Wide{0};
  }
  return *value.constant;
}
MatchArm::FieldTest::Range SubpatternRange(Source& s,
                                           const MatchValuePattern& pattern,
                                           Wide low, Wide high) {
  if (pattern.exclusive) {
    if (low >= high) {
      RecordThreadStop(s, "E0312",
                       "half-open range pattern '" + WideDecimal(low) + ".." +
                           WideDecimal(high) + "' is empty (needs start < end)",
                       pattern.span);
      return {low, low};
    }
    return {low, high - 1};
  } else if (low > high) {
    RecordThreadStop(s, "E0312",
                     "range pattern '" + WideDecimal(low) + "..=" +
                         WideDecimal(high) + "' is empty (start > end)",
                     pattern.span);
    return {low, low};
  } else {
    return {low, high};
  }
}

}  // namespace Agni
