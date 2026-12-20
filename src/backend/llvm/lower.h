#ifndef AGNI_SRC_BACKEND_LLVM_LOWER_H_
#define AGNI_SRC_BACKEND_LLVM_LOWER_H_

#include <llvm-c/Types.h>

#include <cstddef>
#include <expected>
#include <string>

namespace crux {

struct Program;
struct Partition;
struct LoweringOptions;
namespace lowering {
struct IrCounts;
}
// Lowers CGU `cgu` of `partition` (partition/partition.h) into a new module of
// `context` through an LlvmSink (`keep_names`: as above); `counts`, when given,
// receives what lowering emitted. Keep the LLVM C API types local to the sink
// interface.
[[nodiscard]] std::expected<LLVMModuleRef, std::string> LowerToLlvm(
    const Program& program, const Partition& partition, std::size_t cgu,
    const LoweringOptions& options, LLVMContextRef context, bool keep_names,
    lowering::IrCounts* counts = nullptr);

}  // namespace crux

#endif  // AGNI_SRC_BACKEND_LLVM_LOWER_H_
