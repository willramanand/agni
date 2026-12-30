#include "driver/CguArtifacts.hpp"

#include <cstddef>
#include <cstdio>

namespace
{
auto CheckColumns(std::size_t count, bool copying) -> bool
{
    const Agni::CguArtifacts k_Artifacts(count, copying);
    if (k_Artifacts.m_Digests.size() != count || k_Artifacts.m_Sizes.size() != count ||
        k_Artifacts.m_Objects.size() != count || k_Artifacts.m_Reused.size() != count ||
        k_Artifacts.m_StdReused.size() != count || k_Artifacts.m_Callees.size() != (copying ? count : 0))
    {
        return false;
    }
    for (std::size_t i = 0; i < count; ++i)
    {
        if (k_Artifacts.m_Reused[i] || k_Artifacts.m_StdReused[i] || (copying && k_Artifacts.m_Callees[i].has_value()))
        {
            return false;
        }
    }
    return true;
}
} // namespace

auto main() -> int
{
    for (std::size_t count = 0; count < 4; ++count)
    {
        if (!CheckColumns(count, false) || !CheckColumns(count, true))
        {
            std::fprintf(stderr, "incorrect artifact columns for %zu units\n", count);
            return 1;
        }
    }
    return 0;
}
