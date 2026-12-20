#include "backend/llvm/Lower.hpp"

#include <llvm-c/Types.h>

#include <cstddef>
#include <expected>
#include <string>

#include "backend/llvm/LlvmApi.hpp"
#include "backend/llvm/LlvmSink.hpp"
#include "ir/Builder.hpp"
#include "lowering/api/Lower.hpp"
#include "lowering/api/Options.hpp"
#include "model/Program.hpp"

namespace Agni {

std::expected<LLVMModuleRef, std::string> LowerToLlvm(
    const Program& program, const Partition& partition, std::size_t cgu,
    const LoweringOptions& options, LLVMContextRef context, bool keep_names,
    Lowering::IrCounts* counts, Lowering::LowerFailureKind* failure,
    Lowering::LowerDiagnostic* diagnostic) {
  if (failure) {
    *failure = Lowering::LowerFailureKind::None;
  }
  const auto api = TryGetLlvmApi();
  if (!api) {
    if (failure) {
      *failure = Lowering::LowerFailureKind::InternalError;
    }
    return std::unexpected(api.error());
  }
  Lowering::IrTypes types;
  LlvmSink sink(**api, context, "crux", *program.m_Target, keep_names);
  sink.EnableDebug(options.debug);
  auto lowered =
      Lowering::Lower(program, partition, cgu, options, types, sink);
  if (!lowered.ok()) {
    if (failure) {
      *failure = lowered.failure;
    }
    if (diagnostic && lowered.diagnostic) {
      *diagnostic = std::move(*lowered.diagnostic);
    }
    return std::unexpected(std::move(lowered.message));
  }
  if (!sink.Error().empty()) {
    if (failure) {
      *failure = Lowering::LowerFailureKind::InternalError;
    }
    return std::unexpected(sink.Error());
  }
  if (counts) {
    *counts = lowered.counts;
  }
  // H1.5 (D81): `sanitize_address` (the `asan` pass instruments only functions
  // carrying it) comes from lowering (ModuleBuilder::every_function), as in the
  // TextSink.
  return sink.TakeModule();
}

}  // namespace Agni
