#ifndef AGNI_SRC_DRIVER_IR_FAULT_PLAN_H_
#define AGNI_SRC_DRIVER_IR_FAULT_PLAN_H_
#include <cstddef>
#include <expected>
#include <filesystem>
#include <string>

#include "backend/IrFailure.hpp"

namespace Agni {
struct Program;
struct Partition;
struct LoweringOptions;
struct LlvmModule;

struct IrFaultError {
  bool summary_stale = false;
  std::string message;
};

// Read the internal setting once per request. Workers share the same value
// used to bypass cache hits before parsing and checking.
class IrFaultPlan final {
 public:
  IrFaultPlan();
  IrFault Mode() const { return fault_; }
  [[nodiscard]] std::expected<void, IrFaultError> ParseText(
      std::size_t cgu, const Program& program, const Partition& cgus,
      const LoweringOptions& options, const std::filesystem::path& staged_ir,
      LlvmModule& built, std::string& faulted_text,
      std::string& parse_error) const;

 private:
  const IrFault fault_;
};
}  // namespace Agni
#endif  // AGNI_SRC_DRIVER_IR_FAULT_PLAN_H_
