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

namespace Agni
{

auto LowerToLlvm(const Program& program, const Partition& partition, std::size_t cgu, const LoweringOptions& options,
                 LLVMContextRef context, bool keepNames, Lowering::IrCounts* counts,
                 Lowering::LowerFailureKind* failure, Lowering::LowerDiagnostic* diagnostic)
    -> std::expected<LLVMModuleRef, std::string>
{
    if (failure)
    {
        *failure = Lowering::LowerFailureKind::None;
    }
    const auto k_Api = TryGetLlvmApi();
    if (!k_Api)
    {
        if (failure)
        {
            *failure = Lowering::LowerFailureKind::InternalError;
        }
        return std::unexpected(k_Api.error());
    }
    Lowering::IrTypes types;
    LlvmSink sink(**k_Api, context, "agni", *program.m_Target, keepNames);
    sink.EnableDebug(options.m_Debug);
    auto lowered = Lowering::Lower(program, partition, cgu, options, types, sink);
    if (!lowered.Ok())
    {
        if (failure)
        {
            *failure = lowered.m_Failure;
        }
        if (diagnostic && lowered.m_Diagnostic)
        {
            *diagnostic = std::move(*lowered.m_Diagnostic);
        }
        return std::unexpected(std::move(lowered.m_Message));
    }
    if (!sink.Error().empty())
    {
        if (failure)
        {
            *failure = Lowering::LowerFailureKind::InternalError;
        }
        return std::unexpected(sink.Error());
    }
    if (counts)
    {
        *counts = lowered.m_Counts;
    }
    // H1.5 (D81): `sanitize_address` (the `asan` pass instruments only functions
    // carrying it) comes from lowering (ModuleBuilder::every_function), as in the
    // TextSink.
    return sink.TakeModule();
}

} // namespace Agni
