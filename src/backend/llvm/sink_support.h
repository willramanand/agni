#ifndef AGNI_SRC_BACKEND_LLVM_SINK_SUPPORT_H_
#define AGNI_SRC_BACKEND_LLVM_SINK_SUPPORT_H_

#include <string>

namespace Agni {

namespace llvm_internal {
[[noreturn]] void SinkError(const std::string& message);
std::string Unsigiled(const std::string& spelled);
}  // namespace llvm_internal

}  // namespace Agni

#endif  // AGNI_SRC_BACKEND_LLVM_SINK_SUPPORT_H_
