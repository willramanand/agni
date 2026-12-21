#include <cstdint>
#include <string>
#include <vector>

#include "backend/x64/Abi.hpp"
#include "backend/x64/Function.hpp"
#include "backend/x64/FunctionEncoder.hpp"
#include "backend/x64/FunctionIr.hpp"
#include "backend/x64/Registers.hpp"
#include "backend/x64/ValueTypes.hpp"
#include "ir/Builder.hpp"

namespace Agni::X64
{

using Lowering::IrType;
using Lowering::IrTypeNode;
using Lowering::Ref;

// Helper to emit a direct or indirect call
void FunctionEncoder::EmitCall(const FastInst& inst, bool isIndirect)
{
    const auto k_CallPlanRes = PlanCallAbi(m_Environment.m_Types, inst.m_Callee, m_Environment.m_IsWindows);
    if (!k_CallPlanRes)
    {
        FailUnsupported(k_CallPlanRes.error());
        return;
    }
    const auto& callPlan = *k_CallPlanRes;
    const auto k_CallRetPlanRes = PlanReturnAbi(m_Environment.m_Types, inst.m_Callee);
    if (!k_CallRetPlanRes)
    {
        FailUnsupported(k_CallRetPlanRes.error());
        return;
    }
    const auto& callRetPlan = *k_CallRetPlanRes;

    // Build expanded Ref vector matching call_plan param_index (sret first if
    // present)
    std::vector<Ref> allArgs;
    allArgs.reserve(inst.m_Args.size() + (inst.m_Callee.m_Sret ? 1 : 0));
    if (inst.m_Callee.m_Sret)
    {
        allArgs.push_back(inst.m_C);
    }
    for (const auto k_Arg : inst.m_Args)
    {
        allArgs.push_back(k_Arg);
    }

    // Helper to load one ABI param leaf into a target GPR or XMM
    const auto k_LoadArgLeafGpr = [&](const AbiParamLeaf& leaf, Reg dst)
    {
        const Ref k_Arg = allArgs[leaf.m_ParamIndex];
        const IrType k_OrigTy = (inst.m_Callee.m_Sret && leaf.m_ParamIndex == 0)
                                    ? m_Environment.m_Types.Ptr()
                                    : inst.m_Callee.m_Params[leaf.m_ParamIndex - (inst.m_Callee.m_Sret ? 1 : 0)];
        if (k_OrigTy->m_Kind == IrTypeNode::Kind::Struct || k_OrigTy->m_Kind == IrTypeNode::Kind::Array)
        {
            const auto& fv = m_Function.m_Vals[DecodeIdx(k_Arg)];
            if (fv.m_Kind == ValKind::Poison)
            {
                m_Assembler.XorR32R32(dst, dst);
            }
            else
            {
                m_Assembler.LoadMem(ValBytes(leaf.m_Type), dst, Reg::Rbp,
                                    -fv.m_RbpOff + static_cast<int32_t>(leaf.m_FieldOffset));
            }
        }
        else if (IsI128(k_OrigTy))
        {
            const auto& fv = m_Function.m_Vals[DecodeIdx(k_Arg)];
            if (fv.m_Kind == ValKind::ImmInt)
            {
                m_Assembler.MovImm64(dst, leaf.m_FieldOffset == 0 ? fv.m_Imm : fv.m_ImmHi);
            }
            else if (fv.m_Kind == ValKind::Poison)
            {
                m_Assembler.XorR32R32(dst, dst);
            }
            else if (fv.m_Kind == ValKind::Slot)
            {
                m_Assembler.LoadMem(8, dst, Reg::Rbp, -fv.m_RbpOff + static_cast<int32_t>(leaf.m_FieldOffset));
            }
            else
            {
                FailUnsupported("unexpected i128 call arg kind");
                return;
            }
        }
        else
        {
            LoadScalarGpr(k_Arg, leaf.m_Type, dst);
        }
        if (leaf.m_Zext)
        {
            if (leaf.m_Type->m_Kind == IrTypeNode::Kind::Int && leaf.m_Type->m_Bits == 1)
            {
                m_Assembler.AndR64Imm32(dst, 1);
            }
            else if (leaf.m_Type->m_Kind == IrTypeNode::Kind::Int && leaf.m_Type->m_Bits == 8)
            {
                m_Assembler.MovzxR64R8(dst, dst);
            }
            else if (leaf.m_Type->m_Kind == IrTypeNode::Kind::Int && leaf.m_Type->m_Bits == 16)
            {
                m_Assembler.MovzxR64R16(dst, dst);
            }
        }
        else if (leaf.m_Sext)
        {
            if (leaf.m_Type->m_Kind == IrTypeNode::Kind::Int && leaf.m_Type->m_Bits == 8)
            {
                m_Assembler.MovsxR64R8(dst, dst);
            }
            else if (leaf.m_Type->m_Kind == IrTypeNode::Kind::Int && leaf.m_Type->m_Bits == 16)
            {
                m_Assembler.MovsxR64R16(dst, dst);
            }
        }
    };

    const auto k_LoadArgLeafFp = [&](const AbiParamLeaf& leaf, Xmm dst)
    {
        const Ref k_Arg = allArgs[leaf.m_ParamIndex];
        const IrType k_OrigTy = (inst.m_Callee.m_Sret && leaf.m_ParamIndex == 0)
                                    ? m_Environment.m_Types.Ptr()
                                    : inst.m_Callee.m_Params[leaf.m_ParamIndex - (inst.m_Callee.m_Sret ? 1 : 0)];
        const bool k_IsF64 = leaf.m_Type->m_Kind == IrTypeNode::Kind::Double;
        if (k_OrigTy->m_Kind == IrTypeNode::Kind::Struct || k_OrigTy->m_Kind == IrTypeNode::Kind::Array)
        {
            const auto& fv = m_Function.m_Vals[DecodeIdx(k_Arg)];
            if (fv.m_Kind == ValKind::Poison)
            {
                m_Assembler.XorR32R32(Reg::Rax, Reg::Rax);
                m_Assembler.MovXmmGpr(k_IsF64, dst, Reg::Rax);
            }
            else
            {
                m_Assembler.MovfpLoad(k_IsF64, dst, Reg::Rbp, -fv.m_RbpOff + static_cast<int32_t>(leaf.m_FieldOffset));
            }
        }
        else
        {
            LoadFpXmm(k_Arg, k_IsF64, dst, Reg::Rax);
        }
    };

    // 1. Place all stack arguments first (so we can freely use RAX / XMM0)
    for (const auto& leaf : callPlan.m_Leaves)
    {
        if (leaf.m_InReg)
        {
            continue;
        }
        const int32_t k_OutDisp = (m_Environment.m_IsWindows ? 32 : 0) + leaf.m_StackSlot * 8;
        if (leaf.m_IsFp)
        {
            k_LoadArgLeafFp(leaf, Xmm::Xmm0);
            m_Assembler.MovfpStore(leaf.m_Type->m_Kind == IrTypeNode::Kind::Double, Reg::Rsp, k_OutDisp, Xmm::Xmm0);
        }
        else
        {
            k_LoadArgLeafGpr(leaf, Reg::Rax);
            m_Assembler.StoreMem(8, Reg::Rsp, k_OutDisp, Reg::Rax);
        }
    }

    // 2. Load indirect target into R11 (never an argument register on Win64 or
    // SysV!)
    if (isIndirect)
    {
        LoadScalarGpr(inst.m_A, m_Environment.m_Types.Ptr(), Reg::R11);
    }

    // 3. Load all register arguments (note: load FP regs first since load_fp_xmm
    // uses RAX!)
    for (const auto& leaf : callPlan.m_Leaves)
    {
        if (leaf.m_InReg && leaf.m_IsFp)
        {
            k_LoadArgLeafFp(leaf, static_cast<Xmm>(leaf.m_Reg));
        }
    }
    for (const auto& leaf : callPlan.m_Leaves)
    {
        if (leaf.m_InReg && !leaf.m_IsFp)
        {
            k_LoadArgLeafGpr(leaf, static_cast<Reg>(leaf.m_Reg));
        }
    }

    // 4. Variadic call ABI fixups after all argument loads that can use RAX as
    // scratch. An indirect target is already safe in R11.
    if (inst.m_Callee.m_Variadic)
    {
        if (m_Environment.m_IsWindows)
        {
            // Win64 variadic calls require FP register args in slots 0..3 to also be
            // mirrored into the corresponding integer registers (RCX, RDX, R8, R9).
            static constexpr Reg k_WinInt[4] = {Reg::Rcx, Reg::Rdx, Reg::R8, Reg::R9};
            for (const auto& leaf : callPlan.m_Leaves)
            {
                if (leaf.m_InReg && leaf.m_IsFp && leaf.m_Reg < 4)
                {
                    m_Assembler.MovGprXmm(true, k_WinInt[leaf.m_Reg], static_cast<Xmm>(leaf.m_Reg));
                }
            }
        }
        else
        {
            // SysV variadic calls pass the XMM count in AL.
            m_Assembler.MovImm64(Reg::Rax, callPlan.m_XmmArgs);
        }
    }
    if (isIndirect)
    {
        m_Assembler.CallR(Reg::R11);
    }
    else
    {
        m_Assembler.CallSym(Lowering::SymbolOf(inst.m_Callee));
    }

    // 5. Store return value into result slot (and always pop any x87 return
    // leaves).
    if (!callRetPlan.m_IsVoid)
    {
        if (inst.m_Result != 0)
        {
            static constexpr Reg k_RetInt[3] = {Reg::Rax, Reg::Rdx, Reg::Rcx};
            static constexpr Xmm k_RetFp[2] = {Xmm::Xmm0, Xmm::Xmm1};
            const int32_t k_BaseDisp = -m_Function.m_Vals[inst.m_Result].m_RbpOff;
            for (const auto& leaf : callRetPlan.m_Leaves)
            {
                const int32_t k_D = k_BaseDisp + static_cast<int32_t>(leaf.m_Offset);
                if (leaf.m_IsFp)
                {
                    if (leaf.m_RegIdx < 2)
                    {
                        m_Assembler.MovfpStore(leaf.m_Type->m_Kind == IrTypeNode::Kind::Double, Reg::Rbp, k_D,
                                               k_RetFp[leaf.m_RegIdx]);
                    }
                    else
                    {
                        // reg_idx 2 = ST(0), reg_idx 3 = ST(1); forward iteration pops
                        // ST(0) first, then ST(1).
                        m_Assembler.X87Fstp(leaf.m_Type->m_Kind == IrTypeNode::Kind::Double, Reg::Rbp, k_D);
                    }
                }
                else
                {
                    const Reg k_R = k_RetInt[leaf.m_RegIdx];
                    if (leaf.m_Type->m_Kind == IrTypeNode::Kind::Int && leaf.m_Type->m_Bits == 1)
                    {
                        m_Assembler.AndR64Imm32(k_R, 1);
                    }
                    m_Assembler.StoreMem(ValBytes(leaf.m_Type), Reg::Rbp, k_D, k_R);
                }
            }
        }
        else
        {
            for (const auto& leaf : callRetPlan.m_Leaves)
            {
                if (leaf.m_IsFp && leaf.m_RegIdx >= 2)
                {
                    m_Assembler.X87FstpSt0();
                }
            }
        }
    }
}

} // namespace Agni::X64
