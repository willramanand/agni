#pragma once

#include <string>

namespace Agni
{

namespace LlvmInternal
{
// Compare complete printed modules after simplification. The first differing
// entity determines the diagnostic irrespective of declaration order.
auto CompareSinkIr(const std::string& textPrinted, const std::string& llvmPrinted) -> std::string;
} // namespace LlvmInternal

} // namespace Agni
