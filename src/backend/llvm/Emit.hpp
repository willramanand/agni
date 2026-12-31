#pragma once

#include <llvm-c/Types.h>

#include <cstdint>
#include <string>
#include <vector>

#include "backend/llvm/OptReport.hpp"

namespace Agni
{

enum class PgoMode : std::uint8_t
{
    Off,
    Generate,
    Use,
};

enum class TargetCodeModel : std::uint8_t
{
    Default = 0,
    Small = 1,
    Kernel = 2,
    Medium = 3,
    Large = 4,
};

struct EmitOptions
{
    std::string m_Triple;    // set on the module, with the target machine's data layout
    bool m_Optimize = false; // false: default<O0> + CodeGenLevelNone; true:
                             // default<O2> + Default
    bool m_Pic = true;
    // AGNI_INTERNAL_SINK_CHECK: run the LLVM verifier after the pass pipeline too
    // (H1.2a: inlined call sites in functions with debug info must keep `!dbg`);
    // failure -> `error`.
    bool m_VerifyAfterPasses = false;
    // H1.5 (D81): append the `asan` module pass after default<Ox> (clang's
    // OptimizerLast slot).
    bool m_AddressSanitizer = false;
    // H1.5 slice 5d (D81): append `sancov-module` (before `asan`, clang's order);
    // its options come from InitializeFuzzerCoverage().
    bool m_FuzzerCoverage = false;
    // R8.2 (D-R8.11): append `tsan-module,function(tsan)` (clang's
    // ThreadSanitizer passes).
    bool m_ThreadSanitizer = false;
    // H5.2: the target machine's CPU and features (empty CPU resolves to the triple's default).
    std::string m_Cpu = {};
    std::string m_Features = {};
    // P2 a6 (D-P2.35): the level `optimize` runs, 1 (fast-dev recipe,
    // SelectOptRecipe), 2 (O2), or 3 (O3).
    int m_OptLevel = 2;
    // R10.3: pre-link with thinlto-pre-link<Ox> and emit LLVM bitcode via
    // LLVMWriteBitcodeToMemoryBuffer instead of a native object (only when
    // `optimize` is true).
    bool m_ThinLto = false;
    // P07.3: optional assembly capture, post-pass IR capture, and LLVM remark collection.
    bool m_EmitAsm = false;
    bool m_CaptureOptIr = false;
    bool m_CaptureRemarks = false;
    bool m_ExplainInlining = false;
    bool m_ExplainVectorization = false;
    // P09: profile-guided optimization mode and path (directory for Generate,
    // .profdata file for Use).
    PgoMode m_PgoMode = PgoMode::Off;
    std::string m_PgoPath = {};
    // Optional expected Clang data layout override; empty uses ExpectedDataLayoutForTriple(m_Triple).
    std::string m_ExpectedDataLayout = {};
    TargetCodeModel m_CodeModel = TargetCodeModel::Default;
    // Source-based coverage mapping (__llvm_covmap / __llvm_covfun / instrprof).
    bool m_Coverage = false;
};
struct EmitResult
{
    std::string m_Object, m_Error; // error non-empty -> object empty
    double m_LlvmPassesMs = 0.0;
    double m_LlvmMcEmitMs = 0.0;
    std::string m_Assembly;
    std::string m_OptIr;
    std::vector<LlvmOptRemark> m_Remarks;
    bool m_RemarksAvailable = false;
};
// The application chooses pool limits and whether to observe a cache hit.
// The callback is used synchronously and never stored in the pool.
struct LlvmPoolPolicy
{
    bool m_Resident = false;
    void (*m_NoteReuse)() noexcept = nullptr;
    bool m_AllowRetention = true;
};

// Initializes the target for `options.triple` once (x86_64 / aarch64 / arm64 /
// riscv triples), sets the module's triple and data layout, runs the pass
// pipeline and emits an object file. Mutates `module`. Throws
// std::runtime_error only when the LLVM library cannot be loaded
// (GetLlvmApi()).
auto EmitObject(LLVMModuleRef module, const EmitOptions& options, LlvmPoolPolicy pool = {}) -> EmitResult;
// Warms LLVM's process-global DWARF / target / pass-builder static tables once
// on the main thread before the CGU worker pool starts (prevents lazy static
// init races under TSan in an uninstrumented libLLVM). Throws
// std::runtime_error only when the LLVM library cannot be loaded.
void WarmLlvmParallelEmit(const EmitOptions& options, LlvmPoolPolicy pool = {});
// Disposes all pooled `LLVMTargetMachineRef` handles (called on daemon shutdown
// or RSS eviction).
void EvictTargetMachinePool();
struct TargetPoolStats
{
    uint64_t m_Entries = 0;
    uint64_t m_EstimatedBytes = 0;
};
auto GetTargetMachinePoolStats() -> TargetPoolStats;
struct LlvmApi;
// RAII (D24): routes LLVM fatal errors (report_fatal_error) to
// CrashFatalError (platform/crash.h) for its lifetime, then restores LLVM's
// default handler.
class LlvmFatalScope
{
public:
    explicit LlvmFatalScope(const LlvmApi& llvm);
    ~LlvmFatalScope();
    LlvmFatalScope(const LlvmFatalScope&) = delete;
    auto operator=(const LlvmFatalScope&) -> LlvmFatalScope& = delete;
    LlvmFatalScope(LlvmFatalScope&&) = delete;
    auto operator=(LlvmFatalScope&&) -> LlvmFatalScope& = delete;

private:
    const LlvmApi& m_Api;
};

} // namespace Agni
