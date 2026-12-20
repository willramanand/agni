#include "backend/llvm/lower.h"

#include <llvm-c/Types.h>

#include <cstddef>
#include <expected>
#include <string>

#include "backend/llvm/llvm_api.h"
#include "backend/llvm/llvm_sink.h"
#include "ir/builder.h"
#include "lowering/api/lower.h"
#include "lowering/api/options.h"
#include "model/program.h"

namespace crux {

std::expected<LLVMModuleRef, std::string> LowerToLlvm(
    const Program& program, const Partition& partition, std::size_t cgu,
    const LoweringOptions& options, LLVMContextRef context, bool keep_names,
    lowering::IrCounts* counts) {
  const auto api = TryGetLlvmApi();
  if (!api) {
    return std::unexpected(api.error());
  }
  lowering::IrTypes types;
  LlvmSink sink(**api, context, "crux", *program.target, keep_names);
  sink.EnableDebug(options.debug);
  const auto emitted =
      lowering::Lower(program, partition, cgu, options, types, sink);
  if (!sink.Error().empty()) {
    return std::unexpected(sink.Error());
  }
  if (counts) {
    *counts = emitted;
  }
  // H1.5 (D81): `sanitize_address` (the `asan` pass instruments only functions
  // carrying it) comes from lowering (ModuleBuilder::every_function), as in the
  // TextSink.
  return sink.TakeModule();
}

}  // namespace crux
