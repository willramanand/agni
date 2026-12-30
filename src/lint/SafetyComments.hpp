#pragma once

#include <string>
#include <string_view>
#include <vector>

#include "source/Span.hpp"

namespace Agni
{

struct Diagnostic;
struct Source;
struct SourceIndex;

auto IsValidSafetyClass(std::string_view tag) -> bool;

enum class SafetyParse
{
    Missing,
    Valid,
    InvalidClass,
    NonDocComment
};

struct SafetyVerdict
{
    SafetyParse m_Kind = SafetyParse::Missing;
    std::string m_BadTag;
    Span m_Span{};
};

void CollectPrecedingComments(const Source& source, const SourceIndex& index, Span target, Span trailingWindow,
                              std::vector<Span>& out);
auto InspectSafetyComment(std::string_view text, Span cspan) -> SafetyVerdict;
void CheckSafetyTarget(const Source& source, const SourceIndex& index, Span target, Span trailingWindow, Span extraDoc,
                       std::string op, std::string missingMsg, std::vector<Diagnostic>& out);

} // namespace Agni
