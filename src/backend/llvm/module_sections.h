#ifndef AGNI_SRC_BACKEND_LLVM_MODULE_SECTIONS_H_
#define AGNI_SRC_BACKEND_LLVM_MODULE_SECTIONS_H_

#include <llvm-c/Types.h>

#include "target/ObjectFormat.hpp"

namespace Agni {

struct LlvmApi;
namespace llvm_internal {
void FunctionSections(const LlvmApi& api, LLVMModuleRef module,
                      ObjectFormat format);
void CtorsToInitArray(const LlvmApi& api, LLVMModuleRef module);
}  // namespace llvm_internal

}  // namespace Agni

#endif  // AGNI_SRC_BACKEND_LLVM_MODULE_SECTIONS_H_
