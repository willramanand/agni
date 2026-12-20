#ifndef AGNI_SRC_BACKEND_LLVM_TARGET_POOL_H_
#define AGNI_SRC_BACKEND_LLVM_TARGET_POOL_H_

#include <llvm-c/Target.h>
#include <llvm-c/TargetMachine.h>
#include <llvm-c/Transforms/PassBuilder.h>

#include <string>

#include "backend/llvm/emit.h"
#include "backend/llvm/optimization.h"

namespace Agni {

namespace llvm_internal {
// The target machine and its associated data layout move together.
struct PooledMachine {
  LLVMTargetMachineRef tm = nullptr;
  LLVMTargetDataRef data_layout = nullptr;
};

// The recipe and key are owned by the emission call and outlive the leases.
// Only a fully successful emission marks a target machine reusable.
struct MachineLease {
  MachineLease(const LlvmApi& llvm, const std::string& key,
               LlvmPoolPolicy policy);
  ~MachineLease();
  MachineLease(const MachineLease&) = delete;
  MachineLease& operator=(const MachineLease&) = delete;
  const LlvmApi& api;
  const std::string& key;
  bool resident;
  PooledMachine pm;
  bool reusable = false;
};

struct PassOptionsLease {
  PassOptionsLease(const LlvmApi& llvm, const OptRecipe& options,
                   bool resident);
  ~PassOptionsLease();
  PassOptionsLease(const PassOptionsLease&) = delete;
  PassOptionsLease& operator=(const PassOptionsLease&) = delete;
  const LlvmApi& api;
  const OptRecipe& recipe;
  bool resident;
  LLVMPassBuilderOptionsRef handle = nullptr;
};
}  // namespace llvm_internal

}  // namespace Agni

#endif  // AGNI_SRC_BACKEND_LLVM_TARGET_POOL_H_
