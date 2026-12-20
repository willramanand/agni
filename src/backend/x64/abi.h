#ifndef AGNI_SRC_BACKEND_X64_ABI_H_
#define AGNI_SRC_BACKEND_X64_ABI_H_

#include <cstdint>
#include <expected>
#include <string>
#include <vector>

#include "ir/builder.h"

namespace Agni::x64 {

// Plan the same lowered signature for callers and callees. Offsets name
// bytes in the lowered value, not source-level field numbers.

using lowering::Callee;
using lowering::IrType;
using lowering::IrTypes;

// Check if a Callee signature can be lowered with exact ABI parity to LLVM on
// x86_64.
struct AbiReturnPlan {
  bool is_void = true;
  bool is_struct = false;
  struct Leaf {
    IrType type;
    uint64_t offset = 0;
    bool is_fp = false;
    uint8_t reg_idx = 0;  // 0..2 -> RAX/RDX/RCX, or 0..1 -> XMM0/XMM1
  };
  std::vector<Leaf> leaves;
};

struct AbiParamLeaf {
  uint32_t param_index =
      0;  // index in expanded parameter list (including sret at 0 if sret)
  uint64_t field_offset = 0;
  IrType type;
  bool is_fp = false;
  bool zext = false;
  bool sext = false;
  bool in_reg = false;
  uint8_t reg = 0;         // Reg or Xmm
  int32_t stack_slot = 0;  // 0-based outgoing stack slot index
  uint8_t i128_half = 0;   // 0 = normal, 1 = i128 lo half, 2 = i128 hi half
};

struct AbiCallPlan {
  std::vector<AbiParamLeaf> leaves;
  uint32_t outgoing_bytes = 0;  // bytes needed at [rsp + 0 .. outgoing_bytes)
  uint8_t xmm_args = 0;  // SysV register arguments, including fixed parameters
};

[[nodiscard]] std::expected<AbiReturnPlan, std::string> PlanReturnAbi(
    const IrTypes& types, const Callee& callee);
// Plan register/stack assignments for all incoming/outgoing parameters of
// `callee`.
[[nodiscard]] std::expected<AbiCallPlan, std::string> PlanCallAbi(
    const IrTypes& types, const Callee& callee, bool is_windows);

}  // namespace Agni::x64

#endif  // AGNI_SRC_BACKEND_X64_ABI_H_
