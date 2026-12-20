#include "backend/llvm/SinkResources.hpp"

#include <llvm-c/Types.h>

#include <utility>

namespace Agni {

namespace llvm_internal {
SinkResources::~SinkResources() {
  if (di) {
    api.LLVMDisposeDIBuilder(di);
  }
  if (frame_builder) {
    api.LLVMDisposeBuilder(frame_builder);
  }
  if (builder) {
    api.LLVMDisposeBuilder(builder);
  }
  if (module) {
    api.LLVMDisposeModule(module);
  }
}
LLVMModuleRef SinkResources::TakeModule() {
  if (di) {
    api.LLVMDIBuilderFinalize(di);
    api.LLVMDisposeDIBuilder(di);
    di = nullptr;
  }
  return std::exchange(module, nullptr);
}
}  // namespace llvm_internal

}  // namespace Agni
