#include "sema/body/PatternValues.hpp"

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

namespace Agni
{

// H5.4b (D-H5.11): an arm naming a gated variant repeats its conditions (as a
// set of stacked annotations), so the pairing holds in every configuration.
void CheckVariantGate(Source& s, const MatchArm& arm, const Variant& variant)
{
    if (variant.m_TargetConditions.empty())
    {
        return;
    }
    const auto k_Texts = [](const std::vector<TargetPredicate>& conditions)
    {
        std::vector<std::string> result;
        result.reserve(conditions.size());
        for (const auto& condition : conditions)
        {
            result.push_back(TargetAnnotationText(condition));
        }
        std::sort(result.begin(), result.end());
        result.erase(std::unique(result.begin(), result.end()), result.end());
        return result;
    };
    const auto k_Wanted = k_Texts(variant.m_TargetConditions);
    if (k_Texts(arm.m_TargetConditions) != k_Wanted)
    {
        std::string needs;
        for (const auto& text : k_Wanted)
        {
            needs += (needs.empty() ? "" : " ") + text;
        }
        RecordThreadStop(s, "E0122",
                         "an arm for gated variant '" + variant.m_Name + "' repeats its conditions: " + needs,
                         arm.m_Span);
        return;
    }
}
auto PatternConstant(const Program& program, Source& s, const Type& type, const Expr& value) -> Wide
{
    if (value.m_Type != type)
    {
        RecordThreadStop(s, "E0102",
                         "pattern of type '" + DisplayDiagnosticType(program, value.m_Type) + "' cannot match a '" +
                             DisplayDiagnosticType(program, type) + "' value",
                         value.m_Span);
        return Wide{0};
    }
    if (!value.m_Constant)
    {
        RecordThreadStop(s, "E0102", "a match pattern must be a constant literal", value.m_Span);
        return Wide{0};
    }
    return *value.m_Constant;
}
auto SubpatternRange(Source& s, const MatchValuePattern& pattern, Wide low, Wide high) -> MatchArm::FieldTest::Range
{
    if (pattern.m_Exclusive)
    {
        if (low >= high)
        {
            RecordThreadStop(s, "E0312",
                             "half-open range pattern '" + WideDecimal(low) + ".." + WideDecimal(high) +
                                 "' is empty (needs start < end)",
                             pattern.m_Span);
            return {low, low};
        }
        return {low, high - 1};
    }
    if (low > high)
    {
        RecordThreadStop(s, "E0312",
                         "range pattern '" + WideDecimal(low) + "..=" + WideDecimal(high) + "' is empty (start > end)",
                         pattern.m_Span);
        return {low, low};
    }
    else
    {
        return {low, high};
    }
}

} // namespace Agni
