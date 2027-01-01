#pragma once

#include <string>
#include <string_view>

namespace Agni
{

// Copy available native CPU settings while the LLVM messages are owned.
// Leave a missing field unchanged for the driver's target-specific fallback.
void ReadLlvmHostCpu(std::string& name, std::string& features);

// Registers the LLVM target for `triple` (X86, AArch64, RISCV; once per
// process) and returns whether it is available. Returns false when the LLVM
// library cannot be loaded (TryGetLlvmApi()) or when `triple` has no supported
// target; callers must check the return value and query TryGetLlvmApi() if they
// need the load error diagnostic. EmitObject calls it too; the driver calls it
// on the main thread before the CGU pool starts (P1c 13), so workers only read
// LLVM's target registry.
auto InitializeLlvmTarget(std::string_view triple) -> bool;
// True when `triple` targets AArch64 / ARM64.
auto IsAArch64Triple(std::string_view triple) noexcept -> bool;
// True when `triple`'s architecture matches this compiler host architecture.
auto IsHostTripleArch(std::string_view triple) noexcept -> bool;
// Default LLVM target CPU for `triple` (never returns an x86 CPU for AArch64).
auto DefaultCpuForTriple(std::string_view triple) noexcept -> std::string_view;
// Expected Clang data layout for a known Agni target triple, or empty if unknown.
auto ExpectedDataLayoutForTriple(std::string_view triple) noexcept -> std::string_view;
// Compares LLVM's actual data layout string against expected Clang layout.
// Returns "" on ABI-significant agreement, else a diagnostic naming the mismatch.
auto VerifyTargetDataLayout(std::string_view triple, std::string_view actualLayout, std::string_view expectedLayout)
    -> std::string;
// H1.5 slice 5d (D81): sets clang's `-fsanitize=fuzzer` SanitizerCoverage
// cl::opts (edge level, inline 8-bit counters, PC table, trace-cmp) once per
// process; main thread, before the pool.
void InitializeFuzzerCoverage();

} // namespace Agni
