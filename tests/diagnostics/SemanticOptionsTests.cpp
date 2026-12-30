#include "diagnostics/SemanticOptions.hpp"

#include <cstdio>
#include <string>

#include "platform/Environment.hpp"

namespace
{
auto Check(const std::string& value, bool preview, bool verify) -> bool
{
    if (!Agni::ProcessVariable("AGNI_PREVIEW_CAPABILITY_PROMISES", value).Apply() ||
        !Agni::ProcessVariable("AGNI_INTERNAL_VERIFY_INCREMENTAL", value).Apply())
    {
        return false;
    }
    const auto k_Recording = Agni::ReadSemanticOptions(true);
    const auto k_Ordinary = Agni::ReadSemanticOptions(false);
    if (k_Recording.m_PreviewCapabilityPromises != preview || k_Ordinary.m_PreviewCapabilityPromises != preview ||
        k_Recording.m_VerifySummaryEffects != verify || k_Ordinary.m_VerifySummaryEffects)
    {
        std::fprintf(stderr, "Unexpected semantic options for '%s'\n", value.c_str());
        return false;
    }
    return true;
}
} // namespace

auto main() -> int
{
    if (!Check("1", true, true))
    {
        return 1;
    }
    const auto k_First = Agni::ReadSemanticOptions(true);
    if (!Check("0", false, false) || !Check("true", true, false) || !Check("True", false, false) ||
        !Check("on", true, false) || !Check("yes", false, false) || !Check("", false, false))
    {
        return 1;
    }
    return k_First.m_PreviewCapabilityPromises && k_First.m_VerifySummaryEffects ? 0 : 1;
}
