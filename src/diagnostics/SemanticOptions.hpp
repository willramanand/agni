#pragma once

namespace Agni
{

// Captured before checking a program, shared by all workers and closures.
struct SemanticOptions
{
    bool m_PreviewCapabilityPromises = false;
    bool m_VerifySummaryEffects = false;
    bool m_VerifyHints = false;
};

auto ReadSemanticOptions(bool recordingSummaries) -> SemanticOptions;

} // namespace Agni
