#include "backend/llvm/SinkCheck.hpp"

#include <llvm-c/Types.h>

#include <cstddef>
#include <string>

#include "backend/llvm/LlvmApi.hpp"
#include "backend/llvm/Lower.hpp"
#include "backend/llvm/Ownership.hpp"
#include "backend/llvm/SinkDiff.hpp"
#include "lowering/api/Options.hpp"

namespace Agni
{

namespace
{
// Runs instsimplify on `module` and prints it; "" + `error` on a pass failure.
auto SimplifiedText(const LlvmApi& api, LLVMModuleRef module, std::string& error) -> std::string
{
    {
        const OwnedLlvm k_Options(api.m_LlvmCreatePassBuilderOptions(), api.m_LlvmDisposePassBuilderOptions);
        // A null target machine is fine for instsimplify (PassBuilderBindings.cpp).
        if (auto* failure = api.m_LlvmRunPasses(module, "instsimplify", nullptr, k_Options.m_Handle))
        {
            error = TakePassError(api, failure, "instsimplify failed");
        }
    }
    return TakeLlvmMessage(api, api.m_LlvmPrintModuleToString(module));
}
} // namespace
auto SinkMismatch(const LlvmApi& api, const std::string& text, LLVMModuleRef built) -> std::string
{
    // Text side: its own context (W5), names kept (LLParser refuses a
    // discard-names context).
    std::string error;
    std::string textPrinted;
    {
        LlvmModule parsed(api);
        auto* buffer = api.m_LlvmCreateMemoryBufferWithMemoryRangeCopy(text.data(), text.size(), "text sink");
        char* message = nullptr;
        // The legacy parser consumes the buffer even if parsing fails.
        if (api.m_LlvmParseIrInContext(parsed.m_Context, buffer, &parsed.m_Module, &message))
        {
            return "text sink module does not parse: " + TakeLlvmMessage(api, message);
        }
        textPrinted = SimplifiedText(api, parsed.m_Module, error);
    }
    std::string llvmPrinted;
    {
        const OwnedLlvm k_Clone(api.m_LlvmCloneModule(built), api.m_LlvmDisposeModule);
        llvmPrinted = SimplifiedText(api, k_Clone.m_Handle, error);
    }
    if (!error.empty())
    {
        return "instsimplify failed: " + error;
    }
    return LlvmInternal::CompareSinkIr(textPrinted, llvmPrinted);
}
auto CheckSinks(const Program& program, const Partition& partition, std::size_t cgu, const LoweringOptions& options,
                const std::string& text) -> std::string
{
    const auto k_ApiRes = TryGetLlvmApi();
    if (!k_ApiRes)
    {
        return k_ApiRes.error();
    }
    const auto& api = **k_ApiRes;
    // Module before context, on every path (an early exit from lowering
    // included: the LlvmSink inside LowerToLlvm disposes its own module first).
    LlvmModule owned(api);
    auto lowered = LowerToLlvm(program, partition, cgu, options, owned.m_Context, true);
    if (!lowered)
    {
        return lowered.error();
    }
    owned.m_Module = *lowered;
    if (options.m_Debug != LoweringOptions::Debug::None)
    {
        // D75: TextSink prints no metadata; compare the instructions without it.
        api.m_LlvmStripModuleDebugInfo(owned.m_Module);
    }
    return SinkMismatch(api, text, owned.m_Module);
}

} // namespace Agni
