#pragma once

#include <cstddef>
#include <optional>
#include <string>

#include "ir/Builder.hpp"
#include "lowering/api/Lower.hpp"

namespace Agni
{

struct Cgu;
struct LoweringOptions;
struct Partition;
struct Program;
struct TargetDescription;

struct FastX64Result
{
    bool m_Supported = false;
    Lowering::LowerFailureKind m_Failure = Lowering::LowerFailureKind::None;
    std::string m_FallbackReason;
    std::optional<Lowering::LowerDiagnostic> m_Diagnostic;
    // COFF (.obj) on Windows x86_64, ELF64 (.o) on Linux x86_64.
    std::string m_Object;
    Lowering::IrCounts m_Counts;
    double m_LoweringMs = 0.0;
    double m_EmitMs = 0.0;
};

// Reject incompatible targets and options before allocating a sink.
auto FastX64Eligible(const TargetDescription& target, int optLevel, const LoweringOptions& options, const Cgu& cgu,
                     bool emitLlvm, bool thinLto, bool checkSinks) -> bool;

// Lower and emit CGU `cgu` directly to a deterministic x86_64 COFF or ELF64
// object file. Returns an owned object on success. On unsupported input,
// discard the sink and tell the driver why this CGU needs LLVM. Allocation
// failure propagates.
auto EmitCguFastX64(const Program& program, const Partition& partition, size_t cgu, const LoweringOptions& options)
    -> FastX64Result;

} // namespace Agni
