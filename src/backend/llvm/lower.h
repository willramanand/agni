#ifndef AGNI_SRC_BACKEND_LLVM_LOWER_H_
#define AGNI_SRC_BACKEND_LLVM_LOWER_H_

#include <llvm-c/Types.h>

#include <cstddef>
#include <expected>
#include <string>

namespace Agni {

struct Program;
struct Partition;
struct LoweringOptions;
namespace Lowering {
enum class LowerFailureKind;
struct IrCounts;
struct LowerDiagnostic;
}
// Lowers CGU `cgu` of `partition` (partition/partition.h) into a new module of
// `context` through an LlvmSink (`keep_names`: as above); `counts`, when given,
// receives what lowering emitted; `failure`, when given, receives the lowering
// failure kind (internal error, diagnostic, or stale summary). Keep the LLVM C
// API types local to the sink interface.
[[nodiscard]] std::expected<LLVMModuleRef, std::string> LowerToLlvm(
    const Program& program, const Partition& partition, std::size_t cgu,
    const LoweringOptions& options, LLVMContextRef context, bool keep_names,
    Lowering::IrCounts* counts = nullptr,
    Lowering::LowerFailureKind* failure = nullptr,
    Lowering::LowerDiagnostic* diagnostic = nullptr);

}  // namespace Agni

#endif  // AGNI_SRC_BACKEND_LLVM_LOWER_H_
