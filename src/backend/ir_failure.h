#ifndef AGNI_SRC_BACKEND_IR_FAILURE_H_
#define AGNI_SRC_BACKEND_IR_FAILURE_H_

#include <cstddef>
#include <expected>
#include <filesystem>
#include <optional>
#include <string>

namespace Agni {

// Internal fault injection (src/ir_failure.cpp): AGNI_INTERNAL_IR_FAULT makes
// code generation fail on purpose, so every internal-error path is testable in
// every build type. ir-text appends a parse error to the text LLVM parses
// (inject_ir_fault); ir-verify makes lowering add a function the IR verifier
// rejects (LoweringOptions::verify_fault); ir-type makes lowering emit a
// mistyped instruction (type_fault), ir-width a producer return a value of the
// wrong width (width_fault); llvm-fatal makes LLVM report a fatal error
// (fatal_fault), llvm-crash makes the driver fault inside the crash guard
// (RaiseCrashForTest, platform/crash.h), llvm-abort makes it call abort() there
// (abort_for_test); llvm-fatal-refault is llvm-fatal whose report then faults
// (CrashEnvelope::refault_for_test). Any other value (or none) injects nothing.
enum class IrFault {
  None,
  Text,
  Verify,
  Type,
  Width,
  SinkMismatch,
  LlvmFatal,
  LlvmFatalRefault,
  LlvmCrash,
  LlvmAbort
};
IrFault ir_fault(const std::optional<std::string>& value);
// llvm-fatal or llvm-fatal-refault: LLVM reports a fatal error.
inline bool llvm_fatal_fault(IrFault fault) {
  return fault == IrFault::LlvmFatal || fault == IrFault::LlvmFatalRefault;
}
void inject_ir_fault(std::string& ir, IrFault fault);
// `sink-mismatch`: makes the TextSink text the sink check compares differ from
// the LlvmSink module, so the check's fail path can be tested. The written IR
// is untouched.
void inject_sink_fault(std::string& checked_text, IrFault fault);
// Rejected-IR report (src/ir_failure.cpp). The first error line of
// `diagnostics`, the staged module path replaced by `dump_name`, bytes outside
// printable ASCII replaced by '?', capped at `limit` bytes.
std::string ir_error_excerpt(const std::string& diagnostics,
                             const std::string& staged,
                             const std::string& dump_name, size_t limit = 512);
// The rejected module is kept whole as one fixed file per cache slot: a rename
// of the staged module (no copy, so its size costs nothing), replacing the
// slot's previous dump.
std::filesystem::path failed_ir_path(const std::filesystem::path& slot);
[[nodiscard]] std::expected<void, std::string> try_save_failed_ir(
    const std::filesystem::path& staged, const std::filesystem::path& dump);

}  // namespace Agni

#endif  // AGNI_SRC_BACKEND_IR_FAILURE_H_
