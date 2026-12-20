#ifndef AGNI_SRC_BACKEND_LLVM_SINK_RESOURCES_H_
#define AGNI_SRC_BACKEND_LLVM_SINK_RESOURCES_H_

#include <llvm-c/Types.h>

#include "backend/llvm/llvm_api.h"

namespace Agni {

namespace llvm_internal {
// Own every C handle created during sink construction, even if setup of
// runtime declarations throws before the enclosing sink is fully built.
struct SinkResources {
  explicit SinkResources(const LlvmApi& llvm) : api(llvm) {}
  SinkResources(const SinkResources&) = delete;
  SinkResources& operator=(const SinkResources&) = delete;
  ~SinkResources();
  LLVMModuleRef TakeModule();

  const LlvmApi& api;
  LLVMModuleRef module = nullptr;
  LLVMBuilderRef builder = nullptr;
  LLVMBuilderRef frame_builder = nullptr;
  LLVMDIBuilderRef di = nullptr;
};
}  // namespace llvm_internal

}  // namespace Agni

#endif  // AGNI_SRC_BACKEND_LLVM_SINK_RESOURCES_H_
