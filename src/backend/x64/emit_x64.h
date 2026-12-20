#ifndef AGNI_SRC_BACKEND_X64_EMIT_X64_H_
#define AGNI_SRC_BACKEND_X64_EMIT_X64_H_

#include <cstddef>
#include <optional>
#include <string>

#include "ir/builder.h"
#include "lowering/api/lower.h"

namespace Agni {

struct Cgu;
struct LoweringOptions;
struct Partition;
struct Program;
struct TargetDescription;

struct FastX64Result {
  bool supported = false;
  lowering::LowerFailureKind failure = lowering::LowerFailureKind::None;
  std::string fallback_reason;
  std::optional<lowering::LowerDiagnostic> diagnostic;
  // COFF (.obj) on Windows x86_64, ELF64 (.o) on Linux x86_64.
  std::string object;
  lowering::IrCounts counts;
  double lowering_ms = 0.0;
  double emit_ms = 0.0;
};

// Reject incompatible targets and options before allocating a sink.
bool FastX64Eligible(const TargetDescription& target, int opt_level,
                     const LoweringOptions& options, const Cgu& cgu,
                     bool emit_llvm, bool thin_lto, bool check_sinks);

// Lower and emit CGU `cgu` directly to a deterministic x86_64 COFF or ELF64
// object file. Returns an owned object on success. On unsupported input,
// discard the sink and tell the driver why this CGU needs LLVM. Allocation
// failure propagates.
FastX64Result EmitCguFastX64(const Program& program, const Partition& partition,
                             size_t cgu, const LoweringOptions& options);

}  // namespace Agni

#endif  // AGNI_SRC_BACKEND_X64_EMIT_X64_H_
