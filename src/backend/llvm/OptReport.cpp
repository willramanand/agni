#include "backend/llvm/OptReport.hpp"

#include <string>
#include <string_view>

namespace Agni
{

namespace
{

void AppendJsonString(std::string& out, std::string_view text)
{
    static constexpr char k_Hex[] = "0123456789abcdef";
    out.push_back('"');
    for (const char k_Raw : text)
    {
        const auto k_Ch = static_cast<unsigned char>(k_Raw);
        switch (k_Ch)
        {
        case '"':
            out += "\\\"";
            break;
        case '\\':
            out += "\\\\";
            break;
        case '\b':
            out += "\\b";
            break;
        case '\f':
            out += "\\f";
            break;
        case '\n':
            out += "\\n";
            break;
        case '\r':
            out += "\\r";
            break;
        case '\t':
            out += "\\t";
            break;
        default:
            if (k_Ch < 0x20U)
            {
                out += "\\u00";
                out.push_back(k_Hex[(static_cast<unsigned>(k_Ch) >> 4U) & 0x0FU]);
                out.push_back(k_Hex[static_cast<unsigned>(k_Ch) & 0x0FU]);
            }
            else
            {
                out.push_back(static_cast<char>(k_Ch));
            }
            break;
        }
    }
    out.push_back('"');
}

auto ContainsAsciiNoCase(std::string_view haystack, std::string_view needle) noexcept -> bool
{
    if (needle.empty())
    {
        return true;
    }
    if (haystack.size() < needle.size())
    {
        return false;
    }
    const std::size_t k_Limit = haystack.size() - needle.size();
    for (std::size_t i = 0; i <= k_Limit; ++i)
    {
        bool match = true;
        for (std::size_t j = 0; j < needle.size(); ++j)
        {
            unsigned char lhs = static_cast<unsigned char>(haystack[i + j]);
            unsigned char rhs = static_cast<unsigned char>(needle[j]);
            if (lhs >= 'A' && lhs <= 'Z')
            {
                lhs = static_cast<unsigned char>(lhs + ('a' - 'A'));
            }
            if (rhs >= 'A' && rhs <= 'Z')
            {
                rhs = static_cast<unsigned char>(rhs + ('a' - 'A'));
            }
            if (lhs != rhs)
            {
                match = false;
                break;
            }
        }
        if (match)
        {
            return true;
        }
    }
    return false;
}

auto MatchesExplainFilter(std::string_view pass, bool explainInlining, bool explainVectorization) noexcept -> bool
{
    if (!explainInlining && !explainVectorization)
    {
        return true;
    }
    const bool k_IsInline = ContainsAsciiNoCase(pass, "inline");
    const bool k_IsVector = ContainsAsciiNoCase(pass, "vector") || ContainsAsciiNoCase(pass, "slp");
    return (explainInlining && k_IsInline) || (explainVectorization && k_IsVector);
}

void AppendBool(std::string& out, bool value)
{
    out += value ? "true" : "false";
}

void AppendStringField(std::string& out, std::string_view key, std::string_view value, bool comma)
{
    if (comma)
    {
        out.push_back(',');
    }
    AppendJsonString(out, key);
    out.push_back(':');
    AppendJsonString(out, value);
}

void AppendBoolField(std::string& out, std::string_view key, bool value, bool comma)
{
    if (comma)
    {
        out.push_back(',');
    }
    AppendJsonString(out, key);
    out.push_back(':');
    AppendBool(out, value);
}

void AppendStringArrayField(std::string& out, std::string_view key, const std::vector<std::string>& items)
{
    out.push_back(',');
    AppendJsonString(out, key);
    out += ":[";
    for (std::size_t i = 0; i < items.size(); ++i)
    {
        if (i != 0)
        {
            out.push_back(',');
        }
        AppendJsonString(out, items[i]);
    }
    out.push_back(']');
}

} // namespace

auto FormatOptimizationReportJson(const OptReportPayload& payload) -> std::string
{
    std::string out;
    out.reserve(512 + (payload.m_AgniDecisions.size() * 160) + (payload.m_LlvmRemarks.size() * 140));
    out.push_back('{');
    AppendStringField(out, "schema_version", "agni-opt-report 1", false);
    AppendStringField(out, "compiler_version", payload.m_CompilerVersion, true);
    AppendStringField(out, "llvm_version", payload.m_LlvmVersion, true);
    AppendStringField(out, "target_triple", payload.m_TargetTriple, true);
    AppendStringField(out, "cpu", payload.m_Cpu, true);
    AppendStringField(out, "features", payload.m_Features, true);
    out += ",\"opt_level\":";
    out += std::to_string(payload.m_OptLevel);
    AppendBoolField(out, "optimize", payload.m_Optimize, true);
    AppendStringField(out, "lto_mode", payload.m_LtoMode, true);
    AppendStringField(out, "profile_provenance", payload.m_ProfileProvenance, true);
    AppendBoolField(out, "explain_inlining", payload.m_ExplainInlining, true);
    AppendBoolField(out, "explain_vectorization", payload.m_ExplainVectorization, true);
    AppendBoolField(out, "llvm_remarks_available", payload.m_LlvmRemarksAvailable, true);
    AppendStringField(out, "llvm_remarks_status", payload.m_LlvmRemarksStatus, true);

    out += ",\"agni_decisions\":[";
    for (std::size_t i = 0; i < payload.m_AgniDecisions.size(); ++i)
    {
        if (i != 0)
        {
            out.push_back(',');
        }
        const auto& decision = payload.m_AgniDecisions[i];
        out.push_back('{');
        AppendStringField(out, "stage", decision.m_Stage, false);
        AppendStringField(out, "pass", decision.m_Pass, true);
        AppendStringField(out, "function", decision.m_Function, true);
        AppendStringField(out, "span", decision.m_Span, true);
        AppendStringField(out, "decision", decision.m_Decision, true);
        AppendStringField(out, "evidence", decision.m_Evidence, true);
        out += ",\"cost_estimate\":";
        out += std::to_string(decision.m_CostEstimate);
        out.push_back('}');
    }
    out.push_back(']');

    out += ",\"llvm_remarks\":[";
    for (std::size_t i = 0; i < payload.m_LlvmRemarks.size(); ++i)
    {
        if (i != 0)
        {
            out.push_back(',');
        }
        const auto& remark = payload.m_LlvmRemarks[i];
        out.push_back('{');
        out += "\"cgu_index\":";
        out += std::to_string(remark.m_CguIndex);
        AppendStringField(out, "pass", remark.m_Pass, true);
        AppendStringField(out, "decision", remark.m_Decision, true);
        AppendStringField(out, "function", remark.m_Function, true);
        AppendStringField(out, "message", remark.m_Message, true);
        out.push_back('}');
    }
    out.push_back(']');

    AppendStringArrayField(out, "asm_outputs", payload.m_AsmOutputs);
    AppendStringArrayField(out, "opt_ir_outputs", payload.m_OptIrOutputs);
    out.push_back('}');
    return out;
}

auto FormatOptimizationExplainText(const OptReportPayload& payload) -> std::string
{
    std::string out;
    out.reserve((payload.m_AgniDecisions.size() + payload.m_LlvmRemarks.size()) * 96);

    for (const auto& decision : payload.m_AgniDecisions)
    {
        if (!MatchesExplainFilter(decision.m_Pass, payload.m_ExplainInlining, payload.m_ExplainVectorization))
        {
            continue;
        }
        out += "[agni:";
        out += decision.m_Stage;
        out += "] ";
        out += decision.m_Pass;
        out.push_back(' ');
        out += decision.m_Decision;
        if (!decision.m_Function.empty())
        {
            out.push_back(' ');
            out += decision.m_Function;
        }
        if (!decision.m_Span.empty())
        {
            out += " (";
            out += decision.m_Span;
            out.push_back(')');
        }
        if (decision.m_CostEstimate >= 0)
        {
            out += " cost=";
            out += std::to_string(decision.m_CostEstimate);
        }
        if (!decision.m_Evidence.empty())
        {
            out += ": ";
            out += decision.m_Evidence;
        }
        out.push_back('\n');
    }

    for (const auto& remark : payload.m_LlvmRemarks)
    {
        if (!MatchesExplainFilter(remark.m_Pass, payload.m_ExplainInlining, payload.m_ExplainVectorization))
        {
            continue;
        }
        out += "[llvm:cgu";
        out += std::to_string(remark.m_CguIndex);
        out += "] ";
        out += remark.m_Pass;
        out.push_back(' ');
        out += remark.m_Decision;
        if (!remark.m_Function.empty())
        {
            out.push_back(' ');
            out += remark.m_Function;
        }
        if (!remark.m_Message.empty())
        {
            out += ": ";
            out += remark.m_Message;
        }
        out.push_back('\n');
    }

    if (payload.m_LlvmRemarks.empty() && !payload.m_LlvmRemarksAvailable && !payload.m_LlvmRemarksStatus.empty() &&
        payload.m_LlvmRemarksStatus != "captured" && payload.m_LlvmRemarksStatus != "not_requested")
    {
        out += "[llvm] remarks ";
        out += payload.m_LlvmRemarksStatus;
        out.push_back('\n');
    }

    return out;
}

} // namespace Agni
