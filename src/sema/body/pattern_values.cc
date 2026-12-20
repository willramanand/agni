#include "sema/body/pattern_values.h"

#include <algorithm>
#include <string>
#include <vector>

#include "diagnostic_render.hpp"
#include "model/annotation.h"
#include "model/ast.h"
#include "model/declarations.h"
#include "model/type.h"
#include "model/wide_constant.h"
#include "sema/body/numeric_literals.h"
#include "source/source_file.h"
#include "syntax/selection.h"

namespace crux {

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
    s.fail("E0122",
           "an arm for gated variant '" + variant.name +
               "' repeats its conditions: " + needs,
           arm.span);
  }
}
Wide PatternConstant(const Program& program, Source& s, const Type& type,
                     const Expr& value) {
  if (value.type != type) {
    s.fail("E0102",
           "pattern of type '" + display_diagnostic_type(program, value.type) +
               "' cannot match a '" + display_diagnostic_type(program, type) +
               "' value",
           value.span);
  }
  if (!value.constant) {
    s.fail("E0102", "a match pattern must be a constant literal", value.span);
  }
  return *value.constant;
}
MatchArm::FieldTest::Range SubpatternRange(Source& s,
                                           const MatchValuePattern& pattern,
                                           Wide low, Wide high) {
  if (pattern.exclusive) {
    if (low >= high) {
      s.fail("E0312",
             "half-open range pattern '" + WideDecimal(low) + ".." +
                 WideDecimal(high) + "' is empty (needs start < end)",
             pattern.span);
    }
    return {low, high - 1};
  } else if (low > high) {
    s.fail("E0312",
           "range pattern '" + WideDecimal(low) + "..=" + WideDecimal(high) +
               "' is empty (start > end)",
           pattern.span);
  } else {
    return {low, high};
  }
}

}  // namespace crux
