#ifndef AGNI_SRC_BACKEND_LLVM_TARGETS_H_
#define AGNI_SRC_BACKEND_LLVM_TARGETS_H_

#include <string>
#include <string_view>

namespace crux {

// Copy available native CPU settings while the LLVM messages are owned.
// Leave a missing field unchanged for the driver's target-specific fallback.
void ReadLlvmHostCpu(std::string& name, std::string& features);

// Registers the LLVM target for `triple` (X86, AArch64, RISCV; once per
// process) and returns whether it is available. EmitObject calls it too; the
// driver calls it on the main thread before the CGU pool starts (P1c 13), so
// workers only read LLVM's target registry. Throws std::runtime_error only when
// the LLVM library cannot be loaded (GetLlvmApi()).
bool InitializeLlvmTarget(std::string_view triple);
// H1.5 slice 5d (D81): sets clang's `-fsanitize=fuzzer` SanitizerCoverage
// cl::opts (edge level, inline 8-bit counters, PC table, trace-cmp) once per
// process; main thread, before the pool.
void InitializeFuzzerCoverage();

}  // namespace crux

#endif  // AGNI_SRC_BACKEND_LLVM_TARGETS_H_
