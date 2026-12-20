#ifndef AGNI_SRC_BACKEND_LLVM_EMIT_H_
#define AGNI_SRC_BACKEND_LLVM_EMIT_H_

#include <llvm-c/Types.h>

#include <string>

namespace crux {

struct EmitOptions {
  std::string
      triple;  // set on the module, with the target machine's data layout
  bool optimize = false;  // false: default<O0> + CodeGenLevelNone; true:
                          // default<O2> + Default
  bool pic = true;
  // AGNI_INTERNAL_SINK_CHECK: run the LLVM verifier after the pass pipeline too
  // (H1.2a: inlined call sites in functions with debug info must keep `!dbg`);
  // failure -> `error`.
  bool verify_after_passes = false;
  // H1.5 (D81): append the `asan` module pass after default<Ox> (clang's
  // OptimizerLast slot).
  bool address_sanitizer = false;
  // H1.5 slice 5d (D81): append `sancov-module` (before `asan`, clang's order);
  // its options come from InitializeFuzzerCoverage().
  bool fuzzer_coverage = false;
  // R8.2 (D-R8.11): append `tsan-module,function(tsan)` (clang's
  // ThreadSanitizer passes).
  bool thread_sanitizer = false;
  // H5.2: the target machine's CPU and features (llvm_target_cpu /
  // llvm_target_features).
  std::string cpu = "x86-64";
  std::string features = {};
  // P2 a6 (D-P2.35): the level `optimize` runs, 1 (fast-dev recipe,
  // SelectOptRecipe), 2 (O2), or 3 (O3).
  int opt_level = 2;
  // R10.3: pre-link with thinlto-pre-link<Ox> and emit LLVM bitcode via
  // LLVMWriteBitcodeToMemoryBuffer instead of a native object (only when
  // `optimize` is true).
  bool thin_lto = false;
};
struct EmitResult {
  std::string object, error;  // error non-empty -> object empty
  double llvm_passes_ms = 0.0;
  double llvm_mc_emit_ms = 0.0;
};
// The application chooses pool limits and whether to observe a cache hit.
// The callback is used synchronously and never stored in the pool.
struct LlvmPoolPolicy {
  bool resident = false;
  void (*note_reuse)() noexcept = nullptr;
};

// Initializes the target for `options.triple` once (x86_64 / aarch64 / arm64 /
// riscv triples), sets the module's triple and data layout, runs the pass
// pipeline and emits an object file. Mutates `module`. Throws
// std::runtime_error only when the LLVM library cannot be loaded
// (GetLlvmApi()).
EmitResult EmitObject(LLVMModuleRef module, const EmitOptions& options,
                      LlvmPoolPolicy pool = {});
// Warms LLVM's process-global DWARF / target / pass-builder static tables once
// on the main thread before the CGU worker pool starts (prevents lazy static
// init races under TSan in an uninstrumented libLLVM). Throws
// std::runtime_error only when the LLVM library cannot be loaded.
void WarmLlvmParallelEmit(const EmitOptions& options, LlvmPoolPolicy pool = {});
// Disposes all pooled `LLVMTargetMachineRef` handles (called on daemon shutdown
// or RSS eviction).
void EvictTargetMachinePool();
struct LlvmApi;
// RAII (D24): routes LLVM fatal errors (report_fatal_error) to
// crash_fatal_error (platform/crash.h) for its lifetime, then restores LLVM's default
// handler.
class LlvmFatalScope {
 public:
  explicit LlvmFatalScope(const LlvmApi& api);
  ~LlvmFatalScope();
  LlvmFatalScope(const LlvmFatalScope&) = delete;
  LlvmFatalScope& operator=(const LlvmFatalScope&) = delete;
  LlvmFatalScope(LlvmFatalScope&&) = delete;
  LlvmFatalScope& operator=(LlvmFatalScope&&) = delete;

 private:
  const LlvmApi& api_;
};

}  // namespace crux

#endif  // AGNI_SRC_BACKEND_LLVM_EMIT_H_
