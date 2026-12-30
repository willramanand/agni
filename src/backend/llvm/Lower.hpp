#pragma once

#include <llvm-c/Types.h>

#include <cstddef>
#include <expected>
#include <string>

namespace Agni
{

struct Program;
struct Partition;
struct LoweringOptions;
namespace Lowering
{
enum class LowerFailureKind;
struct IrCounts;
struct LowerDiagnostic;
} // namespace Lowering
// Lowers CGU `cgu` of `partition` (partition/partition.h) into a new module of
// `context` through an LlvmSink (`keep_names`: as above); `counts`, when given,
// receives what lowering emitted; `failure`, when given, receives the lowering
// failure kind (internal error, diagnostic, or stale summary). Keep the LLVM C
// API types local to the sink interface.
[[nodiscard]]
auto LowerToLlvm(const Program& program, const Partition& partition, std::size_t cgu, const LoweringOptions& options,
                 LLVMContextRef context, bool keepNames, Lowering::IrCounts* counts = nullptr,
                 Lowering::LowerFailureKind* failure = nullptr, Lowering::LowerDiagnostic* diagnostic = nullptr)
    -> std::expected<LLVMModuleRef, std::string>;

} // namespace Agni
