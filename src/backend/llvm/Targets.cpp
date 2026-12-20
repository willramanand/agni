#include "backend/llvm/Targets.hpp"

#include <iterator>
#include <mutex>
#include <string>
#include <string_view>

#include "backend/llvm/LlvmApi.hpp"
#include "backend/llvm/Ownership.hpp"
#include "support/ToolName.hpp"

namespace Agni {

namespace {
// One LLVM target per architecture, each registered once per process (H7.0b:
// X86, AArch64, RISCV; the arch component of `arch-vendor-os` picks it). Any
// other triple has no target.
bool InitializeTarget(const LlvmApi& api, std::string_view triple) {
  const std::string_view arch = triple.substr(0, triple.find('-'));
  if (arch == "x86_64") {
    static const bool kX86 = [&api] {
      api.LLVMInitializeX86TargetInfo();
      api.LLVMInitializeX86Target();
      api.LLVMInitializeX86TargetMC();
      api.LLVMInitializeX86AsmPrinter();
      return true;
    }();
    return kX86;
  }
  if (arch == "aarch64" || arch == "arm64") {
    static const bool kAarch64 = [&api] {
      api.LLVMInitializeAArch64TargetInfo();
      api.LLVMInitializeAArch64Target();
      api.LLVMInitializeAArch64TargetMC();
      api.LLVMInitializeAArch64AsmPrinter();
      return true;
    }();
    return kAarch64;
  }
  if (arch == "riscv64" || arch == "riscv32") {
    static const bool kRiscv = [&api] {
      api.LLVMInitializeRISCVTargetInfo();
      api.LLVMInitializeRISCVTarget();
      api.LLVMInitializeRISCVTargetMC();
      api.LLVMInitializeRISCVAsmPrinter();
      return true;
    }();
    return kRiscv;
  }
  return false;
}
}  // namespace
void ReadLlvmHostCpu(std::string& name, std::string& features) {
  const auto api_res = TryGetLlvmApi();
  if (!api_res) {
    return;
  }
  const auto& api = **api_res;
  if (char* value = api.LLVMGetHostCPUName()) {
    name = TakeLlvmMessage(api, value);
  }
  if (char* value = api.LLVMGetHostCPUFeatures()) {
    features = TakeLlvmMessage(api, value);
  }
}

bool InitializeLlvmTarget(std::string_view triple) {
  const auto api_res = TryGetLlvmApi();
  if (!api_res) {
    return false;
  }
  return InitializeTarget(**api_res, triple);
}
void InitializeFuzzerCoverage() {
  static std::once_flag once;
  std::call_once(once, [] {
    const auto api_res = TryGetLlvmApi();
    if (!api_res) {
      return;
    }
    // clang -fsanitize=fuzzer: edge coverage, inline 8-bit counters, PC table,
    // trace-cmp (SanitizerCoverage.cpp cl::opts; history.md#debug-sanitizers
    // audit "Sanitizer runtimes").
    static const char* const kArguments[] = {
        k_ToolName.data(), "-sanitizer-coverage-level=3",
        "-sanitizer-coverage-inline-8bit-counters",
        "-sanitizer-coverage-pc-table", "-sanitizer-coverage-trace-compares"};
    (*api_res)->LLVMParseCommandLineOptions(
        static_cast<int>(std::size(kArguments)), kArguments, nullptr);
  });
}

}  // namespace Agni
