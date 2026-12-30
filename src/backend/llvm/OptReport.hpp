#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace Agni
{

struct LlvmOptRemark
{
    std::size_t m_CguIndex = 0;
    std::string m_Pass;     // "inline", "loop-vectorize", "slp-vectorizer", or "other"
    std::string m_Decision; // "applied", "missed", "analysis", "remark"
    std::string m_Function;
    std::string m_Message;
};

struct AgniOptDecision
{
    std::string m_Stage; // "lowering_query", "cross_unit_cost", or "cgu_backend"
    std::string m_Pass;
    std::string m_Function;
    std::string m_Span;
    std::string m_Decision;
    std::string m_Evidence;
    int64_t m_CostEstimate = -1;
};

struct OptReportPayload
{
    std::string m_CompilerVersion;
    std::string m_LlvmVersion;
    std::string m_TargetTriple;
    std::string m_Cpu;
    std::string m_Features;
    int m_OptLevel = 0;
    bool m_Optimize = false;
    std::string m_LtoMode = "off";
    std::string m_ProfileProvenance = "none";
    bool m_ExplainInlining = false;
    bool m_ExplainVectorization = false;
    bool m_LlvmRemarksAvailable = false;
    std::string m_LlvmRemarksStatus; // "captured", "unavailable_at_o0", "not_requested", or "unavailable"
    std::vector<AgniOptDecision> m_AgniDecisions;
    std::vector<LlvmOptRemark> m_LlvmRemarks;
    std::vector<std::string> m_AsmOutputs;
    std::vector<std::string> m_OptIrOutputs;
};

[[nodiscard]]
auto FormatOptimizationReportJson(const OptReportPayload& payload) -> std::string;

[[nodiscard]]
auto FormatOptimizationExplainText(const OptReportPayload& payload) -> std::string;

} // namespace Agni
