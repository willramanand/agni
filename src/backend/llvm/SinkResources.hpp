#pragma once

#include <llvm-c/Types.h>

#include "backend/llvm/LlvmApi.hpp"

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
