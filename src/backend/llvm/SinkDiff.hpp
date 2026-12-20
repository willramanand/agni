#pragma once

#include <string>

namespace Agni {

namespace llvm_internal {
// Compare complete printed modules after simplification. The first differing
// entity determines the diagnostic irrespective of declaration order.
std::string CompareSinkIr(const std::string& text_printed,
                          const std::string& llvm_printed);
}  // namespace llvm_internal

}  // namespace Agni
