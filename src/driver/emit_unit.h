#ifndef AGNI_SRC_DRIVER_EMIT_UNIT_H_
#define AGNI_SRC_DRIVER_EMIT_UNIT_H_

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>

#include "base/Digest.hpp"
#include "ir/Builder.hpp"
#include "lowering/api/Lower.hpp"

namespace Agni {
struct FileRequest;
struct FilePlan;
class IrFaultPlan;
struct Program;
struct Partition;
struct LoweringOptions;

// One worker writes each outcome. Diagnostics, stage timings and reusable
// products are consumed in scheduled order only after all workers join.
struct CguOutcome {
  bool ran = false;
  bool fast_used = false;
  bool summary_stale = false;
  std::string fast_fallback_reason;
  Lowering::IrCounts counts;
  std::string parse_error, verify_error, faulted_text, sink_mismatch,
      emit_error;
  std::optional<Lowering::LowerDiagnostic> diagnostic;
  std::optional<std::string> internal_error;
  double llvm_ir_ms = 0, sink_check_ms = 0, object_generation_ms = 0,
         llvm_passes_ms = 0, llvm_mc_emit_ms = 0, fast_x64_ms = 0;
  Digest digest{};
  std::uint64_t size = 0;
};

struct UnitEmission {
  const FileRequest& file_request;
  const FilePlan& file_plan;
  const IrFaultPlan& fault_plan;
  const Program& program;
  const Partition& cgus;
  const std::filesystem::path& staging;
  const std::filesystem::path& staged_ir;
  const std::filesystem::path& staged_irs;
  const Digest& secret;
  bool check_sinks_enabled;
  std::size_t crash_cgu;

  bool EmitLlvm(std::size_t cgu, const LoweringOptions& options,
                bool run_slow_spin, CguOutcome& outcome) const;
};
inline double ElapsedMs(std::chrono::steady_clock::time_point since) {
  return std::chrono::duration<double, std::milli>(
             std::chrono::steady_clock::now() - since)
      .count();
}
void RunSlowIrHook();
std::string ObjectName(std::size_t index);
std::string IrName(std::size_t index);
}  // namespace Agni
#endif  // AGNI_SRC_DRIVER_EMIT_UNIT_H_
