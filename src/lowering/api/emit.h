#ifndef AGNI_SRC_LOWERING_API_EMIT_H_
#define AGNI_SRC_LOWERING_API_EMIT_H_

#include <cstddef>
#include <optional>
#include <string>

#include "lowering/api/lower.h"
#include "lowering/api/options.h"

namespace crux {

struct Program;
struct Partition;

struct LowerTextOutcome {
  std::string text;
  lowering::LowerFailureKind failure = lowering::LowerFailureKind::None;
  std::string message;
  std::optional<lowering::LowerDiagnostic> diagnostic;
  [[nodiscard]] bool ok() const noexcept {
    return failure == lowering::LowerFailureKind::None;
  }
  [[nodiscard]] bool summary_stale() const noexcept {
    return failure == lowering::LowerFailureKind::SummaryStale;
  }
  [[nodiscard]] bool internal_error() const noexcept {
    return failure == lowering::LowerFailureKind::InternalError;
  }
  [[nodiscard]] bool has_diagnostic() const noexcept {
    return failure == lowering::LowerFailureKind::Diagnostic &&
           diagnostic.has_value();
  }
};

// The textual IR of CGU `cgu` of `partition` (partition/partition.h): what
// --emit-llvm writes as `ir/<cgu>.ll` and the sink check compares with the
// module LLVM built.
LowerTextOutcome llvm_ir(const Program& program, const Partition& partition,
                         size_t cgu, const LoweringOptions& options = {});

}  // namespace crux

#endif  // AGNI_SRC_LOWERING_API_EMIT_H_
