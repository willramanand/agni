#include "sema/inference/Explain.hpp"

#include <cctype>
#include <cstddef>
#include <string>
#include <string_view>

#include "model/Display.hpp"
#include "model/Program.hpp"
#include "sema/inference/Evidence.hpp"

namespace Agni
{

namespace
{

auto IsIdentChar(char c) noexcept -> bool
{
    return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_' || c == '$';
}

auto FormatSanitizedType(const Program& program, const Type& type) -> std::string
{
    return SanitizeDisplayType(DisplayDiagnosticType(program, type));
}

} // namespace

auto SanitizeDisplayType(std::string_view displayType) -> std::string
{
    std::string out;
    out.reserve(displayType.size());
    size_t i = 0;
    while (i < displayType.size())
    {
        if (displayType[i] == '$')
        {
            const std::string_view k_Rest = displayType.substr(i);
            if (k_Rest.starts_with("$Fn"))
            {
                i += 3;
                while (i < displayType.size() && IsIdentChar(displayType[i]))
                {
                    ++i;
                }
                out += "<callable>";
                continue;
            }
            if (k_Rest.starts_with("$closure"))
            {
                i += 8;
                while (i < displayType.size() && IsIdentChar(displayType[i]))
                {
                    ++i;
                }
                out += "<closure>";
                continue;
            }
        }
        out += displayType[i];
        ++i;
    }
    return out;
}

auto FormatOriginClause(const EvidenceOrigin& origin) -> std::string
{
    if (!origin.m_Label.empty())
    {
        return SanitizeDisplayType(origin.m_Label);
    }
    switch (origin.m_Kind)
    {
    case EvidenceKind::ExplicitTypeArg:
        return "explicit type argument";
    case EvidenceKind::Receiver:
        return "receiver";
    case EvidenceKind::ExpectedResult:
        return "expected result type";
    case EvidenceKind::Argument:
        return origin.m_HasArgIndex ? ("argument " + std::to_string(origin.m_ArgIndex + 1)) : "argument";
    case EvidenceKind::ClosureSignature:
        return "closure signature";
    case EvidenceKind::NumericLiteral:
        return "numeric literal";
    case EvidenceKind::GenericDefault:
        return "generic default";
    case EvidenceKind::NumericFallback:
        return "numeric fallback";
    case EvidenceKind::Projection:
        return "associated type projection";
    }
    return "inference";
}

auto ExplainUnresolvedSlot(const Program& program, const InferenceEvidence& evidence, std::string_view paramName)
    -> std::string
{
    std::string msg = "cannot infer type parameter '";
    msg += SanitizeDisplayType(paramName);
    msg += '\'';
    if (!evidence.m_SubjectName.empty())
    {
        msg += " of '";
        msg += SanitizeDisplayType(evidence.m_SubjectName);
        msg += '\'';
    }
    bool hasContext = false;
    for (const auto& slot : evidence.m_Slots)
    {
        if (!slot.m_Type || slot.m_ParamName.empty() || slot.m_ParamName == paramName ||
            slot.m_ParamName.starts_with("$Fn"))
        {
            continue;
        }
        if (!hasContext)
        {
            msg += " (inferred ";
            hasContext = true;
        }
        else
        {
            msg += ", ";
        }
        msg += SanitizeDisplayType(slot.m_ParamName);
        msg += " = ";
        msg += FormatSanitizedType(program, *slot.m_Type);
    }
    if (hasContext)
    {
        msg += ')';
    }
    if (evidence.m_HasUnnamedInitializerArg)
    {
        const std::string k_Callee =
            evidence.m_SubjectName.empty() ? std::string("callee") : SanitizeDisplayType(evidence.m_SubjectName);
        msg += "; write an explicit record type (e.g. 'TypeName { ... }') or an explicit type argument ('";
        msg += k_Callee;
        msg += "<TypeName>(...)')";
    }
    return msg;
}

auto ExplainTypeConflict(const Program& program, const InferenceEvidence& evidence) -> std::string
{
    if (!evidence.m_Conflict)
    {
        return {};
    }
    const TypeConflict& conflict = *evidence.m_Conflict;
    std::string msg = "conflicting types for '";
    msg += SanitizeDisplayType(conflict.m_ParamName);
    msg += '\'';
    if (!evidence.m_SubjectName.empty())
    {
        msg += " in '";
        msg += SanitizeDisplayType(evidence.m_SubjectName);
        msg += '\'';
    }
    msg += ": ";
    msg += FormatSanitizedType(program, conflict.m_First);
    msg += " (from ";
    msg += FormatOriginClause(conflict.m_FirstOrigin);
    msg += ") vs ";
    msg += FormatSanitizedType(program, conflict.m_Second);
    msg += " (from ";
    msg += FormatOriginClause(conflict.m_SecondOrigin);
    msg += ')';
    return msg;
}

auto ExplainBudgetExceeded(const InferenceEvidence& evidence) -> std::string
{
    std::string msg = "type inference limit exceeded";
    if (!evidence.m_SubjectName.empty())
    {
        msg += " for '";
        msg += SanitizeDisplayType(evidence.m_SubjectName);
        msg += '\'';
    }
    if (!evidence.m_BudgetDetail.empty())
    {
        msg += ": ";
        msg += evidence.m_BudgetDetail;
    }
    return msg;
}

} // namespace Agni
