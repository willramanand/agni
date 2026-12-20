#include "diagnostics/ScanReport.hpp"

#include <iostream>
#include <optional>
#include <ostream>

#include "platform/Environment.hpp"

namespace Agni
{

auto DefaultScanReport() -> std::ostream*
{
    static const bool k_Report = []
    {
        const auto k_Env = TryEnvironmentValue("AGNI_INTERNAL_TYPE_SCAN");
        return k_Env && *k_Env == "1";
    }();
    return k_Report ? &std::cerr : nullptr;
}

} // namespace Agni
