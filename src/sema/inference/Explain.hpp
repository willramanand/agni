#pragma once

#include <string>
#include <string_view>

namespace Agni
{

struct EvidenceOrigin;
struct InferenceEvidence;
struct Program;

// Scrubs internal synthetic identifiers (`$Fn*`, `$closure*`) from user-facing type strings (§8.4).
[[nodiscard]]
auto SanitizeDisplayType(std::string_view displayType) -> std::string;

[[nodiscard]]
auto FormatOriginClause(const EvidenceOrigin& origin) -> std::string;

// Lazy diagnostic formatters called only after inference fails (§8.4).
[[nodiscard]]
auto ExplainUnresolvedSlot(const Program& program, const InferenceEvidence& evidence, std::string_view paramName)
    -> std::string;

[[nodiscard]]
auto ExplainTypeConflict(const Program& program, const InferenceEvidence& evidence) -> std::string;

[[nodiscard]]
auto ExplainBudgetExceeded(const InferenceEvidence& evidence) -> std::string;

} // namespace Agni
