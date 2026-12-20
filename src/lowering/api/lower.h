#ifndef AGNI_SRC_LOWERING_API_LOWER_H_
#define AGNI_SRC_LOWERING_API_LOWER_H_

#include <cstddef>
#include <optional>
#include <string>

#include "ir/builder.h"
#include "source/Span.hpp"

namespace Agni {
struct Program;
struct LoweringOptions;
struct Partition;
struct Source;
}  // namespace Agni

namespace Agni::Lowering {
class IrTypes;
class Sink;

enum class LowerFailureKind { None, InternalError, SummaryStale, Diagnostic };

struct LowerDiagnostic {
  const Source* source = nullptr;
  std::string code;
  std::string message;
  Span span{};
};

struct LowerOutcome {
  IrCounts counts;
  LowerFailureKind failure = LowerFailureKind::None;
  std::string message;
  std::optional<LowerDiagnostic> diagnostic;
  [[nodiscard]] bool ok() const noexcept {
    return failure == LowerFailureKind::None;
  }
  [[nodiscard]] bool summary_stale() const noexcept {
    return failure == LowerFailureKind::SummaryStale;
  }
  [[nodiscard]] bool internal_error() const noexcept {
    return failure == LowerFailureKind::InternalError;
  }
  [[nodiscard]] bool has_diagnostic() const noexcept {
    return failure == LowerFailureKind::Diagnostic && diagnostic.has_value();
  }
};

// Lowers CGU `cgu` of `partition` (partition/partition.h) into `sink`
// (crux::llvm_ir passes a TextSink, LowerToLlvm an LlvmSink); `types` (fresh
// per CGU) owns every IR type the sink sees. Returns what was emitted
// (IrCounts) or a sticky failure (internal error / stale summary).
LowerOutcome Lower(const Program& program, const Partition& partition,
                   size_t cgu, const LoweringOptions& options, IrTypes& types,
                   Sink& sink);
}  // namespace Agni::Lowering

#endif  // AGNI_SRC_LOWERING_API_LOWER_H_
