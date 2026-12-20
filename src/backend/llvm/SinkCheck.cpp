#include "backend/llvm/SinkCheck.hpp"

#include <llvm-c/Types.h>

#include <cstddef>
#include <string>

#include "backend/llvm/LlvmApi.hpp"
#include "backend/llvm/Lower.hpp"
#include "backend/llvm/Ownership.hpp"
#include "backend/llvm/SinkDiff.hpp"
#include "lowering/api/Options.hpp"

namespace Agni {

namespace {
// Runs instsimplify on `module` and prints it; "" + `error` on a pass failure.
std::string SimplifiedText(const LlvmApi& api, LLVMModuleRef module,
                           std::string& error) {
  {
    const OwnedLlvm options(api.LLVMCreatePassBuilderOptions(),
                            api.LLVMDisposePassBuilderOptions);
    // A null target machine is fine for instsimplify (PassBuilderBindings.cpp).
    if (auto* failure = api.LLVMRunPasses(module, "instsimplify", nullptr,
                                          options.handle)) {
      error = TakePassError(api, failure, "instsimplify failed");
    }
  }
  return TakeLlvmMessage(api, api.LLVMPrintModuleToString(module));
}
}  // namespace
std::string SinkMismatch(const LlvmApi& api, const std::string& text,
                         LLVMModuleRef built) {
  // Text side: its own context (W5), names kept (LLParser refuses a
  // discard-names context).
  std::string error;
  std::string text_printed;
  {
    LlvmModule parsed(api);
    auto* buffer = api.LLVMCreateMemoryBufferWithMemoryRangeCopy(
        text.data(), text.size(), "text sink");
    char* message = nullptr;
    // The legacy parser consumes the buffer even if parsing fails.
    if (api.LLVMParseIRInContext(parsed.context, buffer, &parsed.module,
                                 &message)) {
      return "text sink module does not parse: " +
             TakeLlvmMessage(api, message);
    }
    text_printed = SimplifiedText(api, parsed.module, error);
  }
  std::string llvm_printed;
  {
    const OwnedLlvm clone(api.LLVMCloneModule(built), api.LLVMDisposeModule);
    llvm_printed = SimplifiedText(api, clone.handle, error);
  }
  if (!error.empty()) {
    return "instsimplify failed: " + error;
  }
  return llvm_internal::CompareSinkIr(text_printed, llvm_printed);
}
std::string CheckSinks(const Program& program, const Partition& partition,
                       std::size_t cgu, const LoweringOptions& options,
                       const std::string& text) {
  const auto api_res = TryGetLlvmApi();
  if (!api_res) {
    return api_res.error();
  }
  const auto& api = **api_res;
  // Module before context, on every path (an early exit from lowering
  // included: the LlvmSink inside LowerToLlvm disposes its own module first).
  LlvmModule owned(api);
  auto lowered =
      LowerToLlvm(program, partition, cgu, options, owned.context, true);
  if (!lowered) {
    return lowered.error();
  }
  owned.module = *lowered;
  if (options.debug != LoweringOptions::Debug::None) {
    // D75: TextSink prints no metadata; compare the instructions without it.
    api.LLVMStripModuleDebugInfo(owned.module);
  }
  return SinkMismatch(api, text, owned.module);
}

}  // namespace Agni
