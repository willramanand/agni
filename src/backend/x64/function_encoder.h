#ifndef AGNI_SRC_BACKEND_X64_FUNCTION_ENCODER_H_
#define AGNI_SRC_BACKEND_X64_FUNCTION_ENCODER_H_

#include <cstdint>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "backend/x64/abi.h"
#include "backend/x64/assembler.h"
#include "backend/x64/function.h"
#include "backend/x64/function_ir.h"
#include "backend/x64/registers.h"
#include "ir/builder.h"

namespace Agni::x64 {

using Lowering::IrType;
using Lowering::Ref;

// Per-function state shared by the frame planner and instruction encoders.
// Label, slot and PHI indices are local to one encoding request.
class FunctionEncoder {
 public:
  FunctionEncoder(FastFunc& function, FunctionEnvironment environment)
      : function_(function), environment_(environment) {}
  EncodedFunction Encode();

 private:
  unsigned ValBytes(IrType t);
  void LoadI128(Ref r, Reg dst_lo, Reg dst_hi);
  void StoreSlotI128(uint32_t v_idx, Reg src_lo, Reg src_hi);
  void EmitSymAddr(Reg dst, const std::string& sym, int64_t addend);
  void LoadScalarGpr(Ref r, IrType t, Reg dst);
  void LoadFpXmm(Ref r, bool is_f64, Xmm dst, Reg scratch_gpr);
  void StoreSlotGpr(uint32_t v_idx, IrType t, Reg src);
  void StoreSlotFp(uint32_t v_idx, bool is_f64, Xmm src);
  void EmitCopyBytes(Reg dst_ptr, Reg src_ptr, uint64_t n);
  void EmitZeroBytes(Reg dst_ptr, uint64_t n);
  void StoreValToMem(Ref src, IrType t, Reg dst_base, int32_t dst_disp);
  void CopyRbpSlot(int32_t dst_off, int32_t src_off, IrType t);
  void EmitPhiCopies(uint32_t pred, uint32_t succ);
  bool HasPhiCopies(uint32_t pred, uint32_t succ);
  void EmitIntrinsic(const FastInst& inst);
  void EmitCall(const FastInst& inst, bool is_indirect);
  uint64_t PlanFrame();
  void EmitPrologue(uint64_t total_frame);
  void EmitAtomicRmw(const FastInst& inst);
  void EmitGep(const FastInst& inst);
  void EmitICmp(const FastInst& inst);
  void EmitFCmp(const FastInst& inst);
  void EmitBinary(const FastInst& inst);
  void EmitCast(const FastInst& inst);
  void EmitSwitch(const FastInst& inst, uint32_t bi);
  void EmitRet(const FastInst& inst);
  void EmitInstruction(const FastInst& inst, uint32_t bi);

  struct PhiStage {
    uint32_t src_val = 0;
    IrType type{};
    int32_t tmp_rbp_off = 0;
  };

  FastFunc& function_;
  FunctionEnvironment environment_;
  X64Asm assembler_;
  std::unordered_map<uint64_t, std::vector<PhiStage>> phi_staged_;
  int32_t i128_tmp_a_ = 0;
  int32_t i128_tmp_b_ = 0;
  std::vector<uint32_t> block_labels_;
  uint32_t epilogue_label_ = 0;
  AbiReturnPlan return_plan_;
  std::string error_;
  [[nodiscard]] bool HasError() const noexcept {
    return !error_.empty() || assembler_.HasError();
  }
  void FailUnsupported(std::string msg) {
    if (error_.empty()) {
      error_ = std::move(msg);
    }
  }
};

}  // namespace Agni::x64

#endif  // AGNI_SRC_BACKEND_X64_FUNCTION_ENCODER_H_
