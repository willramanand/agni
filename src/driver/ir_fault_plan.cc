#include "driver/ir_fault_plan.h"

#include <cstddef>
#include <filesystem>
#include <string>

#include "backend/ir_failure.h"
#include "backend/llvm/llvm_api.h"
#include "backend/llvm/ownership.h"
#include "lowering/api/emit.h"
#include "platform/environment.h"

namespace crux {
IrFaultPlan::IrFaultPlan()
    : fault_(ir_fault(EnvironmentValue("AGNI_INTERNAL_IR_FAULT"))) {}

void IrFaultPlan::ParseText(std::size_t cgu, const Program& program,
                            const Partition& cgus,
                            const LoweringOptions& options,
                            const std::filesystem::path& staged_ir,
                            LlvmModule& built, std::string& faulted_text,
                            std::string& parse_error) const {
  if (this->fault_ == IrFault::Text && cgu == 0) {
    // The parser requires a context that keeps names. ParseIRInContext2
    // borrows the buffer, so keep it alive through the call.
    faulted_text = llvm_ir(program, cgus, cgu, options);
    inject_ir_fault(faulted_text, fault_);
    const auto& api = built.api;
    const LlvmBuffer buffer(api, faulted_text, staged_ir.string());
    char* message = nullptr;
    if (api.LLVMParseIRInContext2(built.context, buffer.buffer, &built.module,
                                  &message)) {
      parse_error = TakeLlvmMessage(api, message, "no diagnostic");
    }
  }
}
}  // namespace crux
