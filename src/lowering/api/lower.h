#ifndef AGNI_SRC_LOWERING_API_LOWER_H_
#define AGNI_SRC_LOWERING_API_LOWER_H_

#include <cstddef>
#include <string>

#include "ir/builder.h"

namespace crux {
struct Program;
struct LoweringOptions;
struct Partition;
}  // namespace crux

namespace crux::lowering {
class IrTypes;
class Sink;

enum class LowerFailureKind { None, InternalError, SummaryStale };

struct LowerOutcome {
  IrCounts counts;
  LowerFailureKind failure = LowerFailureKind::None;
  std::string message;
  [[nodiscard]] bool ok() const noexcept {
    return failure == LowerFailureKind::None;
  }
  [[nodiscard]] bool summary_stale() const noexcept {
    return failure == LowerFailureKind::SummaryStale;
  }
  [[nodiscard]] bool internal_error() const noexcept {
    return failure == LowerFailureKind::InternalError;
  }
};

// Lowers CGU `cgu` of `partition` (partition/partition.h) into `sink`
// (crux::llvm_ir passes a TextSink, LowerToLlvm an LlvmSink); `types` (fresh
// per CGU) owns every IR type the sink sees. Returns what was emitted
// (IrCounts) or a sticky failure (internal error / stale summary).
LowerOutcome Lower(const Program& program, const Partition& partition,
                   size_t cgu, const LoweringOptions& options, IrTypes& types,
                   Sink& sink);
}  // namespace crux::lowering

#endif  // AGNI_SRC_LOWERING_API_LOWER_H_
