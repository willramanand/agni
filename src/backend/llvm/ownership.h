#ifndef AGNI_SRC_BACKEND_LLVM_OWNERSHIP_H_
#define AGNI_SRC_BACKEND_LLVM_OWNERSHIP_H_

#include <llvm-c/Error.h>
#include <llvm-c/Types.h>

#include <string>
#include <string_view>

#include "backend/llvm/llvm_api.h"

namespace Agni {

// The C binding table supplies the matching deleter for each owned result.
// Borrowed references and buffers consumed by the legacy parser stay outside
// this type. In particular, the pass error and message allocators differ.
template <class Handle, class Dispose>
struct OwnedLlvm {
  OwnedLlvm(Handle value, Dispose deleter) : handle(value), dispose(deleter) {}
  OwnedLlvm(const OwnedLlvm&) = delete;
  OwnedLlvm& operator=(const OwnedLlvm&) = delete;
  ~OwnedLlvm() {
    if (handle) {
      dispose(handle);
    }
  }

  Handle handle;
  Dispose dispose;
};

struct LlvmModule {
  explicit LlvmModule(const LlvmApi& llvm)
      : api(llvm), context(llvm.LLVMContextCreate()) {}
  LlvmModule(const LlvmModule&) = delete;
  LlvmModule& operator=(const LlvmModule&) = delete;
  ~LlvmModule() {
    if (module) {
      api.LLVMDisposeModule(module);
    }
    api.LLVMContextDispose(context);
  }

  const LlvmApi& api;
  LLVMContextRef context;
  LLVMModuleRef module = nullptr;
};

// The caller retains this buffer throughout a borrowing IR parse.
struct LlvmBuffer {
  LlvmBuffer(const LlvmApi& llvm, std::string_view text,
             const std::string& name)
      : api(llvm),
        buffer(api.LLVMCreateMemoryBufferWithMemoryRangeCopy(
            text.data(), text.size(), name.c_str())) {}
  LlvmBuffer(const LlvmBuffer&) = delete;
  LlvmBuffer& operator=(const LlvmBuffer&) = delete;
  ~LlvmBuffer() { api.LLVMDisposeMemoryBuffer(buffer); }

  const LlvmApi& api;
  LLVMMemoryBufferRef buffer;
};

inline std::string TakeLlvmMessage(
    const LlvmApi& api, char* text,
    std::string_view fallback = "unknown LLVM error") {
  const OwnedLlvm owner(text, api.LLVMDisposeMessage);
  return text ? std::string(text) : std::string(fallback);
}

inline std::string TakePassError(const LlvmApi& api, LLVMErrorRef error,
                                 std::string_view fallback) {
  const OwnedLlvm owner(api.LLVMGetErrorMessage(error),
                        api.LLVMDisposeErrorMessage);
  return owner.handle ? std::string(owner.handle) : std::string(fallback);
}

}  // namespace Agni

#endif  // AGNI_SRC_BACKEND_LLVM_OWNERSHIP_H_
