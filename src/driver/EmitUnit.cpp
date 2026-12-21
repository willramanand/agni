#include "driver/EmitUnit.hpp"

#include <llvm-c/Analysis.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <utility>

#include "backend/IrFailure.hpp"
#include "backend/llvm/Emit.hpp"
#include "backend/llvm/LlvmApi.hpp"
#include "backend/llvm/Lower.hpp"
#include "backend/llvm/Ownership.hpp"
#include "backend/llvm/SinkCheck.hpp"
#include "cache/Products.hpp"
#include "driver/FilePlan.hpp"
#include "driver/FileRequest.hpp"
#include "driver/IrFaultPlan.hpp"
#include "driver/LlvmSession.hpp"
#include "lowering/api/Emit.hpp"
#include "model/SummaryStale.hpp"
#include "noop.hpp"
#include "platform/Crash.hpp"
#include "platform/Environment.hpp"
#include "platform/Files.hpp"
#include "target.hpp"

namespace Agni {
namespace {
// Test-only (perf gate tests): AGNI_INTERNAL_SLOW_LLVM_IR_MS=N (decimal, <=
// 600000) makes the llvm_ir stage busy-wait N ms. A spin, not a sleep: the gate
// compares child-tree CPU time, which a sleeping process would not raise.
// Anything else (empty, non-digits, too large) is ignored.
std::uint64_t SlowLlvmIrMs() {
  constexpr std::uint64_t kCeiling = 600000;
  const auto raw_env = TryEnvironmentValue("AGNI_INTERNAL_SLOW_LLVM_IR_MS");
  const auto raw = raw_env ? *raw_env : std::optional<std::string>{};
  if (!raw || raw->empty() || raw->size() > 6) {
    return 0;
  }
  std::uint64_t value = 0;
  for (char c : *raw) {
    if (c < '0' || c > '9') {
      return 0;
    }
    value = value * 10 + static_cast<std::uint64_t>(c - '0');
  }
  return value <= kCeiling ? value : 0;
}
void SpinFor(std::uint64_t milliseconds) {
  const auto until = std::chrono::steady_clock::now() +
                     std::chrono::milliseconds(milliseconds);
  volatile std::uint64_t sink = 0;
  while (std::chrono::steady_clock::now() < until) {
    sink = sink + 1;
  }
}

}  // namespace
void RunSlowIrHook() { SpinFor(SlowLlvmIrMs()); }
std::string ObjectName(std::size_t index) {
  return "cgu-" + std::to_string(index) + ".o";
}
std::string IrName(std::size_t index) { return std::to_string(index) + ".ll"; }

bool UnitEmission::EmitLlvm(std::size_t cgu, const LoweringOptions& options,
                            bool run_slow_spin, CguOutcome& outcome) const {
  const auto fault = fault_plan.Mode();
  outcome.ran = true;
  std::optional<LlvmModule> built;
  auto started = std::chrono::steady_clock::now();
  {
    const auto api_res = TryGetLlvmApi();
    if (!api_res) {
      outcome.internal_error = api_res.error();
      return false;
    }
    built.emplace(**api_res);
    const auto& api = built->m_Api;
    if (fault == IrFault::Text && cgu == 0) {
      if (auto parsed = fault_plan.ParseText(cgu, program, cgus, options,
                                             staged_ir, *built,
                                             outcome.faulted_text,
                                             outcome.parse_error);
          !parsed) {
        if (parsed.error().summary_stale) {
          outcome.summary_stale = true;
          return false;
        }
        outcome.internal_error = parsed.error().message;
        return false;
      }
    } else {
      Lowering::LowerFailureKind failure = Lowering::LowerFailureKind::None;
      Lowering::LowerDiagnostic diag;
      auto lowered = LowerToLlvm(program, cgus, cgu, options, built->m_Context,
                                 false, &outcome.counts, &failure, &diag);
      if (!lowered) {
        if (failure == Lowering::LowerFailureKind::SummaryStale) {
          outcome.summary_stale = true;
          return false;
        }
        if (failure == Lowering::LowerFailureKind::Diagnostic) {
          outcome.diagnostic = std::move(diag);
          return false;
        }
        outcome.internal_error = lowered.error();
        return false;
      }
      built->m_Module = *lowered;
    }
    // Once per build: in the first CGU it rebuilds (reused ones never lower).
    if (run_slow_spin) {
      RunSlowIrHook();
    }
    if (built->m_Module) {
      char* message = nullptr;
      if (api.m_LlvmVerifyModule(built->m_Module, LLVMReturnStatusAction,
                               &message)) {
        outcome.verify_error = TakeLlvmMessage(api, message, "no diagnostic");
      } else if (message) {
        api.m_LlvmDisposeMessage(message);
      }
    }
    if (file_request.emit_llvm && outcome.parse_error.empty() &&
        outcome.verify_error.empty()) {
      if (file_plan.address_sanitizer || file_plan.thread_sanitizer) {
        // H1.5 (D513): the kept IR is the module the asan pass gets, with
        // its `sanitize_address` attributes (the TextSink prints them
        // too, D689); sanitize off keeps the TextSink text (G5 snapshots).
        const OwnedLlvm printed(api.m_LlvmPrintModuleToString(built->m_Module),
                                api.m_LlvmDisposeMessage);
        if (auto wr =
                TryWriteWholeFile(staged_irs / IrName(cgu), printed.m_Handle);
            !wr) {
          outcome.internal_error = wr.error();
          return false;
        }
      } else {
        auto text = LlvmIr(program, cgus, cgu, options);
        if (!text.Ok()) {
          if (text.SummaryStale()) {
            outcome.summary_stale = true;
            return false;
          }
          if (text.HasDiagnostic()) {
            outcome.diagnostic = std::move(text.m_Diagnostic);
            return false;
          }
          outcome.internal_error = text.m_Message;
          return false;
        }
        if (auto wr = TryWriteWholeFile(staged_irs / IrName(cgu), text.m_Text);
            !wr) {
          outcome.internal_error = wr.error();
          return false;
        }
      }
    }
  }
  outcome.llvm_ir_ms = ElapsedMs(started);
  if (!outcome.parse_error.empty() || !outcome.verify_error.empty()) {
    return false;
  }
  if (check_sinks_enabled) {
    // Test-only (ctest ir-sink-equivalence, D22): the LlvmSink must build what
    // the TextSink prints, and the builder must count what the text holds.
    started = std::chrono::steady_clock::now();
    auto text_out = LlvmIr(program, cgus, cgu, options);
    if (!text_out.Ok()) {
      if (text_out.SummaryStale()) {
        outcome.summary_stale = true;
        return false;
      }
      if (text_out.HasDiagnostic()) {
        outcome.diagnostic = std::move(text_out.m_Diagnostic);
        return false;
      }
      outcome.internal_error = text_out.m_Message;
      return false;
    }
    auto text = std::move(text_out.m_Text);
    Counters printed;
    printed.count_ir(text);
    if (printed.functions_lowered != outcome.counts.m_Functions ||
        printed.ir_instructions != outcome.counts.m_Instructions) {
      outcome.sink_mismatch = "IR counts differ: text " +
                              std::to_string(printed.functions_lowered) +
                              " defines, " +
                              std::to_string(printed.ir_instructions) +
                              " instructions vs builder " +
                              std::to_string(outcome.counts.m_Functions) + ", " +
                              std::to_string(outcome.counts.m_Instructions);
    } else {
      InjectSinkFault(text, fault);
      outcome.sink_mismatch = CheckSinks(program, cgus, cgu, options, text);
    }
    outcome.sink_check_ms = ElapsedMs(started);
    if (!outcome.sink_mismatch.empty()) {
      return false;
    }
  }
  started = std::chrono::steady_clock::now();
  if (fault == IrFault::LlvmCrash && cgu == crash_cgu) {
    RaiseCrashForTest();
  }
  if (fault == IrFault::LlvmAbort && cgu == crash_cgu) {
    AbortForTest();
  }
  const auto emitted = EmitObject(
      built->m_Module,
      {file_plan.triple, file_plan.optimize, true, check_sinks_enabled,
       file_plan.address_sanitizer, file_plan.fuzzer,
       file_plan.thread_sanitizer, llvm_target_cpu(file_plan.build),
       llvm_target_features(file_plan.build), file_request.opt_level,
       file_plan.thin_lto},
      DriverLlvmPool());
  outcome.llvm_passes_ms = emitted.m_LlvmPassesMs;
  outcome.llvm_mc_emit_ms = emitted.m_LlvmMcEmitMs;
  if (emitted.m_Error.empty()) {
    if (auto wr =
            TryWriteWholeFile(staging / ObjectName(cgu), emitted.m_Object);
        !wr) {
      outcome.internal_error = wr.error();
      return false;
    }
    outcome.digest = ProductDigest(secret, emitted.m_Object);
    outcome.size = emitted.m_Object.size();
  }
  outcome.emit_error = emitted.m_Error;
  built.reset();
  outcome.object_generation_ms = ElapsedMs(started);
  return outcome.emit_error.empty();
}
}  // namespace Agni
