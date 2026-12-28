#include "diagnostics/SemanticOptions.hpp"

#include <optional>

#include "platform/Environment.hpp"

namespace Agni
{

auto ReadSemanticOptions(bool recordingSummaries) -> SemanticOptions
{
    const auto k_Preview = TryAgniEnv("PREVIEW_CAPABILITY_PROMISES");
    bool verifyEffects = false;
    if (recordingSummaries)
    {
        const auto k_Verify = TryEnvironmentValue("AGNI_INTERNAL_VERIFY_INCREMENTAL");
        verifyEffects = k_Verify && *k_Verify == "1";
    }
    const auto k_VerifyHints = TryEnvironmentValue("AGNI_VERIFY_HINTS");
    return {
        .m_PreviewCapabilityPromises =
            k_Preview && *k_Preview && (**k_Preview == "1" || **k_Preview == "on" || **k_Preview == "true"),
        .m_VerifySummaryEffects = verifyEffects,
        .m_VerifyHints = k_VerifyHints && *k_VerifyHints == "1",
    };
}

} // namespace Agni
