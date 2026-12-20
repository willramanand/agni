#include "backend/llvm/lower.h"

#include <llvm-c/Types.h>

#include <cstddef>

#include "backend/llvm/llvm_api.h"
#include "backend/llvm/llvm_sink.h"
#include "lowering/api/lower.h"
#include "lowering/api/options.h"
#include "lowering/builder.hpp"
#include "model/program.h"

namespace crux {

LLVMModuleRef LowerToLlvm(const Program& program, const Partition& partition,
                          std::size_t cgu, const LoweringOptions& options,
                          LLVMContextRef context, bool keep_names,
                          lowering::IrCounts* counts) {
  lowering::IrTypes types;
  LlvmSink sink(GetLlvmApi(), context, "crux", *program.target, keep_names);
  sink.EnableDebug(options.debug);
  const auto emitted =
      lowering::Lower(program, partition, cgu, options, types, sink);
  if (counts) {
    *counts = emitted;
  }
  // H1.5 (D81): `sanitize_address` (the `asan` pass instruments only functions
  // carrying it) comes from lowering (ModuleBuilder::every_function), as in the
  // TextSink.
  return sink.TakeModule();
}

}  // namespace crux
