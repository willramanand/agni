#include "platform/InputLimits.hpp"

#include <cstddef>
#include <string>

#include "platform/Environment.hpp"

namespace Agni
{
auto ReadLoweredLimit(const char* name, size_t ceiling) -> size_t
{
    const auto k_Raw = TryEnvironmentValue(name);
    if (!k_Raw || !*k_Raw || (*k_Raw)->empty())
    {
        return ceiling;
    }
    size_t value = 0;
    for (const char k_C : **k_Raw)
    {
        if (k_C < '0' || k_C > '9')
        {
            return ceiling;
        }
        const auto k_Digit = static_cast<size_t>(k_C - '0');
        if (value > ceiling / 10 || (value == ceiling / 10 && k_Digit > ceiling % 10))
        {
            return ceiling;
        }
        value = value * 10 + k_Digit;
    }
    return value;
}
auto MetadataSizeLimit() -> size_t
{
    static const size_t k_Limit = ReadLoweredLimit("AGNI_INTERNAL_METADATA_LIMIT", k_MetadataSizeCeiling);
    return k_Limit;
}
auto MetadataSizeLimitText() -> std::string
{
    return "the " + std::to_string(MetadataSizeLimit()) + "-byte metadata limit";
}

} // namespace Agni
