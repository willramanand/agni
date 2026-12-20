#pragma once

#include <cstdint>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "backend/x64/Abi.hpp"
#include "backend/x64/Assembler.hpp"
#include "backend/x64/Function.hpp"
#include "backend/x64/FunctionIr.hpp"
#include "backend/x64/Registers.hpp"
#include "ir/Builder.hpp"

namespace Agni::X64
{

using Lowering::IrType;
using Lowering::Ref;

// Per-function state shared by the frame planner and instruction encoders.
// Label, slot and PHI indices are local to one encoding request.
class FunctionEncoder
{
public:
    FunctionEncoder(FastFunc& function, FunctionEnvironment environment)
        : m_Function(function), m_Environment(environment)
    {
    }
    auto Encode() -> EncodedFunction;

private:
    auto ValBytes(IrType t) -> unsigned;
    void LoadI128(Ref r, Reg dstLo, Reg dstHi);
    void StoreSlotI128(uint32_t vIdx, Reg srcLo, Reg srcHi);
    void EmitSymAddr(Reg dst, const std::string& sym, int64_t addend);
    void LoadScalarGpr(Ref r, IrType t, Reg dst);
    void LoadFpXmm(Ref r, bool isF64, Xmm dst, Reg scratchGpr);
    void StoreSlotGpr(uint32_t vIdx, IrType t, Reg src);
    void StoreSlotFp(uint32_t vIdx, bool isF64, Xmm src);
    void EmitCopyBytes(Reg dstPtr, Reg srcPtr, uint64_t n);
    void EmitZeroBytes(Reg dstPtr, uint64_t n);
    void StoreValToMem(Ref src, IrType t, Reg dstBase, int32_t dstDisp);
    void CopyRbpSlot(int32_t dstOff, int32_t srcOff, IrType t);
    void EmitPhiCopies(uint32_t pred, uint32_t succ);
    auto HasPhiCopies(uint32_t pred, uint32_t succ) -> bool;
    void EmitIntrinsic(const FastInst& inst);
    void EmitCall(const FastInst& inst, bool isIndirect);
    auto PlanFrame() -> uint64_t;
    void EmitPrologue(uint64_t totalFrame);
    void EmitAtomicRmw(const FastInst& inst);
    void EmitGep(const FastInst& inst);
    void EmitICmp(const FastInst& inst);
    void EmitFCmp(const FastInst& inst);
    void EmitBinary(const FastInst& inst);
    void EmitCast(const FastInst& inst);
    void EmitSwitch(const FastInst& inst, uint32_t bi);
    void EmitRet(const FastInst& inst);
    void EmitInstruction(const FastInst& inst, uint32_t bi);

    struct PhiStage
    {
        uint32_t m_SrcVal = 0;
        IrType m_Type{};
        int32_t m_TmpRbpOff = 0;
    };

    FastFunc& m_Function;
    FunctionEnvironment m_Environment;
    X64Asm m_Assembler;
    std::unordered_map<uint64_t, std::vector<PhiStage>> m_PhiStaged;
    int32_t m_I128TmpA = 0;
    int32_t m_I128TmpB = 0;
    std::vector<uint32_t> m_BlockLabels;
    uint32_t m_EpilogueLabel = 0;
    AbiReturnPlan m_ReturnPlan;
    std::string m_Error;
    [[nodiscard]]
    auto HasError() const noexcept -> bool
    {
        return !m_Error.empty() || m_Assembler.HasError();
    }
    void FailUnsupported(std::string msg)
    {
        if (m_Error.empty())
        {
            m_Error = std::move(msg);
        }
    }
};

} // namespace Agni::X64
