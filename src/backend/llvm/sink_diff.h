#ifndef AGNI_SRC_BACKEND_LLVM_SINK_DIFF_H_
#define AGNI_SRC_BACKEND_LLVM_SINK_DIFF_H_

#include <string>

namespace crux {

namespace llvm_internal {
// Compare complete printed modules after simplification. The first differing
// entity determines the diagnostic irrespective of declaration order.
std::string CompareSinkIr(const std::string& text_printed,
                          const std::string& llvm_printed);
}  // namespace llvm_internal

}  // namespace crux

#endif  // AGNI_SRC_BACKEND_LLVM_SINK_DIFF_H_
