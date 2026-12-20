#include <cstdint>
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

using Lowering::Attribute;
using Lowering::IrType;
using Lowering::IrTypeNode;

// Helper to emit parallel-safe PHI copies for edge (pred -> succ).
void FunctionEncoder::CopyRbpSlot(int32_t dstOff, int32_t srcOff, IrType t)
{
    if (dstOff == srcOff)
    {
        return;
    }
    if (IsFpType(t))
    {
        const bool k_IsF64 = t->m_Kind == IrTypeNode::Kind::Double;
        m_Assembler.MovfpLoad(k_IsF64, Xmm0, Rbp, -srcOff);
        m_Assembler.MovfpStore(k_IsF64, Rbp, -dstOff, Xmm0);
    }
    else if (IsI128(t))
    {
        m_Assembler.LoadMem(8, Rax, Rbp, -srcOff);
        m_Assembler.LoadMem(8, Rdx, Rbp, -srcOff + 8);
        m_Assembler.StoreMem(8, Rbp, -dstOff, Rax);
        m_Assembler.StoreMem(8, Rbp, -dstOff + 8, Rdx);
    }
    else if (IsScalarType(t))
    {
        const unsigned k_B = ValBytes(t);
        m_Assembler.LoadMem(k_B, Rax, Rbp, -srcOff);
        m_Assembler.StoreMem(k_B, Rbp, -dstOff, Rax);
    }
    else
    {
        const uint64_t k_Sz = m_Environment.m_Types.AllocSize(t);
        if (k_Sz > 0)
        {
            m_Assembler.LeaMem(R10, Rbp, -dstOff);
            m_Assembler.LeaMem(R11, Rbp, -srcOff);
            EmitCopyBytes(R10, R11, k_Sz);
        }
    }
}

void FunctionEncoder::EmitPhiCopies(uint32_t pred, uint32_t succ)
{
    const uint64_t k_Key = (static_cast<uint64_t>(pred) << 32U) | succ;
    const auto k_It = m_Function.m_PhiCopies.find(k_Key);
    if (k_It == m_Function.m_PhiCopies.end())
    {
        return;
    }
    const auto k_StagedIt = m_PhiStaged.find(k_Key);
    if (k_StagedIt != m_PhiStaged.end())
    {
        // Phase 1: snapshot every conflicting source slot into its dedicated temp
        // slot.
        for (const auto& st : k_StagedIt->second)
        {
            CopyRbpSlot(st.m_TmpRbpOff, m_Function.m_Vals[st.m_SrcVal].m_RbpOff, st.m_Type);
        }
    }
    // Phase 2: write all PHI destinations, reading staged sources from their temp
    // slots.
    for (const auto& cp : k_It->second)
    {
        if (IsFnRef(cp.m_Src))
        {
            const uint32_t k_SrcIdx = DecodeIdx(cp.m_Src);
            if (k_SrcIdx == cp.m_DestVal)
            {
                continue; // self-copy no-op
            }
            if (k_StagedIt != m_PhiStaged.end())
            {
                int32_t stagedOff = 0;
                for (const auto& st : k_StagedIt->second)
                {
                    if (st.m_SrcVal == k_SrcIdx)
                    {
                        stagedOff = st.m_TmpRbpOff;
                        break;
                    }
                }
                if (stagedOff != 0)
                {
                    CopyRbpSlot(m_Function.m_Vals[cp.m_DestVal].m_RbpOff, stagedOff, cp.m_Type);
                    continue;
                }
            }
        }
        StoreValToMem(cp.m_Src, cp.m_Type, Rbp, -m_Function.m_Vals[cp.m_DestVal].m_RbpOff);
    }
}

auto FunctionEncoder::HasPhiCopies(uint32_t pred, uint32_t succ) -> bool
{
    const uint64_t k_Key = (static_cast<uint64_t>(pred) << 32U) | succ;
    return m_Function.m_PhiCopies.contains(k_Key);
}

void FunctionEncoder::EmitSwitch(const FastInst& inst, uint32_t bi)
{
    if (IsI128(inst.m_Type))
    {
        LoadI128(inst.m_A, R8, R9);
        for (const auto& [k_CaseRef, k_TargetBlk] : inst.m_SwitchCases)
        {
            LoadI128(k_CaseRef, Rax, Rdx);
            m_Assembler.XorRr(8, Rax, R8);
            m_Assembler.XorRr(8, Rdx, R9);
            m_Assembler.OrRr(8, Rax, Rdx);
            if (!HasPhiCopies(bi, k_TargetBlk))
            {
                m_Assembler.Jcc(CcE, m_BlockLabels[k_TargetBlk]);
            }
            else
            {
                const uint32_t k_NextCmp = m_Assembler.NewLabel();
                m_Assembler.Jcc(CcNe, k_NextCmp);
                EmitPhiCopies(bi, k_TargetBlk);
                m_Assembler.Jmp(m_BlockLabels[k_TargetBlk]);
                m_Assembler.Bind(k_NextCmp);
            }
        }
        EmitPhiCopies(bi, inst.m_Target1);
        m_Assembler.Jmp(m_BlockLabels[inst.m_Target1]);
        return;
    }
    const unsigned k_B = ValBytes(inst.m_Type);
    const bool k_IsI1 = inst.m_Type->m_Kind == IrTypeNode::Kind::Int && inst.m_Type->m_Bits == 1;
    LoadScalarGpr(inst.m_A, inst.m_Type, Rax);
    if (k_IsI1)
    {
        m_Assembler.AndR64Imm32(Rax, 1);
    }
    for (const auto& [k_CaseRef, k_TargetBlk] : inst.m_SwitchCases)
    {
        LoadScalarGpr(k_CaseRef, inst.m_Type, Rcx);
        if (k_IsI1)
        {
            m_Assembler.AndR64Imm32(Rcx, 1);
        }
        m_Assembler.CmpRr(k_B, Rax, Rcx);
        if (!HasPhiCopies(bi, k_TargetBlk))
        {
            m_Assembler.Jcc(CcE, m_BlockLabels[k_TargetBlk]);
        }
        else
        {
            const uint32_t k_NextCmp = m_Assembler.NewLabel();
            m_Assembler.Jcc(CcNe, k_NextCmp);
            EmitPhiCopies(bi, k_TargetBlk);
            m_Assembler.Jmp(m_BlockLabels[k_TargetBlk]);
            m_Assembler.Bind(k_NextCmp);
        }
    }
    EmitPhiCopies(bi, inst.m_Target1);
    m_Assembler.Jmp(m_BlockLabels[inst.m_Target1]);
}

void FunctionEncoder::EmitRet(const FastInst& inst)
{
    if (!m_ReturnPlan.m_IsVoid)
    {
        static constexpr Reg k_RetInt[3] = {Rax, Rdx, Rcx};
        static constexpr Xmm k_RetFp[2] = {Xmm0, Xmm1};
        if (!m_ReturnPlan.m_IsStruct && IsI128(m_Function.m_Callee.m_Result))
        {
            LoadI128(inst.m_A, Rax, Rdx);
        }
        else if (!m_ReturnPlan.m_IsStruct)
        {
            const auto& leaf = m_ReturnPlan.m_Leaves[0];
            if (leaf.m_IsFp)
            {
                LoadFpXmm(inst.m_A, leaf.m_Type->m_Kind == IrTypeNode::Kind::Double, Xmm0, Rax);
            }
            else
            {
                LoadScalarGpr(inst.m_A, leaf.m_Type, Rax);
                bool zext = (leaf.m_Type->m_Kind == IrTypeNode::Kind::Int && leaf.m_Type->m_Bits == 1);
                bool sext = false;
                for (const auto k_K : m_Function.m_Callee.m_ResultAttributes.m_Kinds)
                {
                    if (k_K == Attribute::ZeroExt)
                    {
                        zext = true;
                    }
                    if (k_K == Attribute::SignExt)
                    {
                        sext = true;
                    }
                }
                if (zext)
                {
                    if (leaf.m_Type->m_Bits == 1)
                    {
                        m_Assembler.AndR64Imm32(Rax, 1);
                    }
                    else if (leaf.m_Type->m_Bits == 8)
                    {
                        m_Assembler.MovzxR64R8(Rax, Rax);
                    }
                    else if (leaf.m_Type->m_Bits == 16)
                    {
                        m_Assembler.MovzxR64R16(Rax, Rax);
                    }
                }
                else if (sext)
                {
                    if (leaf.m_Type->m_Bits == 8)
                    {
                        m_Assembler.MovsxR64R8(Rax, Rax);
                    }
                    else if (leaf.m_Type->m_Bits == 16)
                    {
                        m_Assembler.MovsxR64R16(Rax, Rax);
                    }
                }
            }
        }
        else
        {
            const auto& fv = m_Function.m_Vals[DecodeIdx(inst.m_A)];
            for (const auto& leaf : m_ReturnPlan.m_Leaves)
            {
                const int32_t k_D = -fv.m_RbpOff + static_cast<int32_t>(leaf.m_Offset);
                if (leaf.m_IsFp)
                {
                    if (leaf.m_RegIdx < 2)
                    {
                        if (fv.m_Kind == ValKind::Poison)
                        {
                            m_Assembler.XorR32R32(R10, R10);
                            m_Assembler.MovXmmGpr(leaf.m_Type->m_Kind == IrTypeNode::Kind::Double,
                                                  k_RetFp[leaf.m_RegIdx], R10);
                        }
                        else
                        {
                            m_Assembler.MovfpLoad(leaf.m_Type->m_Kind == IrTypeNode::Kind::Double,
                                                  k_RetFp[leaf.m_RegIdx], Rbp, k_D);
                        }
                    }
                }
                else
                {
                    const Reg k_Dst = k_RetInt[leaf.m_RegIdx];
                    if (fv.m_Kind == ValKind::Poison)
                    {
                        m_Assembler.XorR32R32(k_Dst, k_Dst);
                    }
                    else
                    {
                        m_Assembler.LoadMem(ValBytes(leaf.m_Type), k_Dst, Rbp, k_D);
                        if (leaf.m_Type->m_Kind == IrTypeNode::Kind::Int && leaf.m_Type->m_Bits == 1)
                        {
                            m_Assembler.AndR64Imm32(k_Dst, 1);
                        }
                    }
                }
            }
            // Push x87 return leaves in reverse order (reg_idx 3 -> ST(1),
            // then reg_idx 2 -> ST(0)) to match LLVM RetCC_X86_64_C.
            for (auto it = m_ReturnPlan.m_Leaves.rbegin(); it != m_ReturnPlan.m_Leaves.rend(); ++it)
            {
                if (it->m_IsFp && it->m_RegIdx >= 2)
                {
                    if (fv.m_Kind == ValKind::Poison)
                    {
                        m_Assembler.X87Fldz();
                    }
                    else
                    {
                        const int32_t k_D = -fv.m_RbpOff + static_cast<int32_t>(it->m_Offset);
                        m_Assembler.X87Fld(it->m_Type->m_Kind == IrTypeNode::Kind::Double, Rbp, k_D);
                    }
                }
            }
        }
    }
    m_Assembler.Jmp(m_EpilogueLabel);
}

} // namespace Agni::X64
