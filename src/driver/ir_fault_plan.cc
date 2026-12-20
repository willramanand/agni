#include "driver/ir_fault_plan.h"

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
        return ir_fault(env ? *env : std::optional<std::string>{});
      }()) {}

std::expected<void, IrFaultError> IrFaultPlan::ParseText(
    std::size_t cgu, const Program& program, const Partition& cgus,
    const LoweringOptions& options, const std::filesystem::path& staged_ir,
    LlvmModule& built, std::string& faulted_text,
    std::string& parse_error) const {
  if (this->fault_ == IrFault::Text && cgu == 0) {
    // The parser requires a context that keeps names. ParseIRInContext2
    // borrows the buffer, so keep it alive through the call.
    auto lowered = llvm_ir(program, cgus, cgu, options);
    if (!lowered.ok()) {
      if (lowered.summary_stale()) {
        return std::unexpected(IrFaultError{true, {}});
      }
      return std::unexpected(IrFaultError{false, lowered.message});
    }
    faulted_text = std::move(lowered.text);
    inject_ir_fault(faulted_text, fault_);
    const auto& api = built.api;
    const LlvmBuffer buffer(api, faulted_text, staged_ir.string());
    char* message = nullptr;
    if (api.LLVMParseIRInContext2(built.context, buffer.buffer, &built.module,
                                  &message)) {
      parse_error = TakeLlvmMessage(api, message, "no diagnostic");
    }
  }
  return {};
}
}  // namespace Agni
