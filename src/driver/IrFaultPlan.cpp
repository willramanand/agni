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

namespace Agni {
IrFaultPlan::IrFaultPlan()
    : fault_([] {
        const auto env = TryEnvironmentValue("AGNI_INTERNAL_IR_FAULT");
        return ParseIrFault(env ? *env : std::optional<std::string>{});
      }()) {}

std::expected<void, IrFaultError> IrFaultPlan::ParseText(
    std::size_t cgu, const Program& program, const Partition& cgus,
    const LoweringOptions& options, const std::filesystem::path& staged_ir,
    LlvmModule& built, std::string& faulted_text,
    std::string& parse_error) const {
  if (this->fault_ == IrFault::Text && cgu == 0) {
    // The parser requires a context that keeps names. ParseIRInContext2
    // borrows the buffer, so keep it alive through the call.
    auto lowered = LlvmIr(program, cgus, cgu, options);
    if (!lowered.Ok()) {
      if (lowered.SummaryStale()) {
        return std::unexpected(IrFaultError{true, {}});
      }
      return std::unexpected(IrFaultError{false, lowered.m_Message});
    }
    faulted_text = std::move(lowered.m_Text);
    InjectIrFault(faulted_text, fault_);
    const auto& api = built.m_Api;
    const LlvmBuffer buffer(api, faulted_text, staged_ir.string());
    char* message = nullptr;
    if (api.m_LlvmParseIrInContext2(built.m_Context, buffer.m_Buffer, &built.m_Module,
                                  &message)) {
      parse_error = TakeLlvmMessage(api, message, "no diagnostic");
    }
  }
  return {};
}
}  // namespace Agni
