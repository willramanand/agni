#include "driver/IrFaultPlan.hpp"

#include <cstddef>
#include <expected>
#include <filesystem>
#include <string>
#include <utility>

#include "backend/IrFailure.hpp"
#include "backend/llvm/LlvmApi.hpp"
#include "backend/llvm/Ownership.hpp"
#include "lowering/api/Emit.hpp"
#include "platform/Environment.hpp"

namespace Agni
{
IrFaultPlan::IrFaultPlan()
    : k_Fault(
          []
          {
              const auto k_Env = TryEnvironmentValue("AGNI_INTERNAL_IR_FAULT");
              return ParseIrFault(k_Env ? *k_Env : std::optional<std::string>{});
          }())
{
}

auto IrFaultPlan::ParseText(std::size_t cgu, const Program& program, const Partition& cgus,
                            const LoweringOptions& options, const std::filesystem::path& stagedIr, LlvmModule& built,
                            std::string& faultedText, std::string& parseError) const
    -> std::expected<void, IrFaultError>
{
    if (this->k_Fault == IrFault::Text && cgu == 0)
    {
        // The parser requires a context that keeps names. ParseIRInContext2
        // borrows the buffer, so keep it alive through the call.
        auto lowered = LlvmIr(program, cgus, cgu, options);
        if (!lowered.Ok())
        {
            if (lowered.SummaryStale())
            {
                return std::unexpected(IrFaultError{true, {}});
            }
            return std::unexpected(IrFaultError{false, lowered.m_Message});
        }
        faultedText = std::move(lowered.m_Text);
        InjectIrFault(faultedText, k_Fault);
        const auto& api = built.m_Api;
        const LlvmBuffer k_Buffer(api, faultedText, stagedIr.string());
        char* message = nullptr;
        if (api.m_LlvmParseIrInContext2(built.m_Context, k_Buffer.m_Buffer, &built.m_Module, &message))
        {
            parseError = TakeLlvmMessage(api, message, "no diagnostic");
        }
    }
    return {};
}
} // namespace Agni
