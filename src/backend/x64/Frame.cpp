#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

#include "backend/x64/Abi.hpp"
#include "backend/x64/Bytes.hpp"
#include "backend/x64/Function.hpp"
#include "backend/x64/FunctionEncoder.hpp"
#include "backend/x64/FunctionIr.hpp"
#include "backend/x64/Registers.hpp"
#include "backend/x64/ValueTypes.hpp"
#include "ir/Builder.hpp"

namespace Agni::X64
{

using Lowering::BinOp;
using Lowering::CastOp;
using Lowering::IrType;
using Lowering::IrTypeNode;
using Lowering::Ref;

auto FunctionEncoder::PlanFrame() -> uint64_t
{
    // Frame layout
    //    Allocate downward-aligned stack slots for all allocas, Slot SSA values,
    //    and any temporary staging slots needed to break parallel PHI
    //    write-before-read hazards. Win64 saves RBP/RDI/RSI via prologue pushes
    //    (preserving 16-byte RBP alignment), so `frame_cursor` starts at 0 on
    //    both Windows and Linux.
    uint64_t frameCursor = 0;
    const auto k_AllocSlot = [&](uint64_t size, uint64_t align) -> int32_t
    {
        const uint64_t k_Al = std::max<uint64_t>(8, align);
        if (k_Al > 16)
        {
            FailUnsupported("stack slot alignment > 16 -> LLVM fallback");
            return 0;
        }
        const uint64_t k_Sz = std::max<uint64_t>(8, RoundUpU64(size, 8));
        frameCursor = RoundUpU64(frameCursor + k_Sz, k_Al);
        if (frameCursor > (uint64_t{1} << 29U))
        {
            FailUnsupported("stack frame exceeds 512 MiB");
            return 0;
        }
        return static_cast<int32_t>(frameCursor);
    };

    for (size_t i = 1; i < m_Function.m_Vals.size(); ++i)
    {
        auto& v = m_Function.m_Vals[i];
        if (v.m_Kind == ValKind::AllocaPtr || v.m_Kind == ValKind::Slot)
        {
            const uint64_t k_Sz = m_Environment.m_Types.AllocSize(v.m_Type);
            const uint64_t k_Al = m_Environment.m_Types.Alignment(v.m_Type);
            v.m_RbpOff = k_AllocSlot(k_Sz, k_Al);
        }
    }

    // Pre-allocate staging temp slots for any PHI edge with a write-before-read
    // hazard (e.g., swap cycles `%p1 <- %p2; %p2 <- %p1` or chains `%p1 <- %x;
    // %p2 <- %p1`).
    for (const auto& [k_EdgeKey, k_Copies] : m_Function.m_PhiCopies)
    {
        if (k_Copies.size() < 2)
        {
            continue;
        }
        std::unordered_set<uint32_t> writtenBefore;
        std::unordered_set<uint32_t> stagedSet;
        std::vector<PhiStage> stages;
        for (const auto& cp : k_Copies)
        {
            if (IsFnRef(cp.m_Src))
            {
                const uint32_t k_SrcIdx = DecodeIdx(cp.m_Src);
                if (k_SrcIdx != cp.m_DestVal && m_Function.m_Vals[k_SrcIdx].m_Kind == ValKind::Slot &&
                    writtenBefore.contains(k_SrcIdx) && !stagedSet.contains(k_SrcIdx))
                {
                    const int32_t k_TmpOff = k_AllocSlot(m_Environment.m_Types.AllocSize(cp.m_Type),
                                                         m_Environment.m_Types.Alignment(cp.m_Type));
                    stages.push_back(PhiStage{k_SrcIdx, cp.m_Type, k_TmpOff});
                    stagedSet.insert(k_SrcIdx);
                }
            }
            writtenBefore.insert(cp.m_DestVal);
        }
        if (!stages.empty())
        {
            m_PhiStaged.emplace(k_EdgeKey, std::move(stages));
        }
    }

    // Compute maximum outgoing call argument area needed by any call in this
    // function.
    uint32_t maxOutgoing = 0;
    bool hasAnyCall = false;
    bool needsI128RtTemps = false;
    for (const auto& blk : m_Function.m_Blocks)
    {
        for (const auto& inst : blk.m_Insts)
        {
            if (inst.m_Kind == InstKind::Call)
            {
                const std::string k_Sym = Lowering::SymbolOf(inst.m_Callee);
                if (!k_Sym.starts_with("llvm."))
                {
                    hasAnyCall = true;
                    const auto k_Plan = PlanCallAbi(m_Environment.m_Types, inst.m_Callee, m_Environment.m_IsWindows);
                    if (!k_Plan)
                    {
                        FailUnsupported(k_Plan.error());
                        return 0;
                    }
                    maxOutgoing = std::max(maxOutgoing, k_Plan->m_OutgoingBytes);
                }
            }
            else if (inst.m_Kind == InstKind::CallIndirect)
            {
                hasAnyCall = true;
                const auto k_Plan = PlanCallAbi(m_Environment.m_Types, inst.m_Callee, m_Environment.m_IsWindows);
                if (!k_Plan)
                {
                    FailUnsupported(k_Plan.error());
                    return 0;
                }
                maxOutgoing = std::max(maxOutgoing, k_Plan->m_OutgoingBytes);
            }
            else if (inst.m_Kind == InstKind::Binary && IsI128(inst.m_Type))
            {
                const auto k_Bop = static_cast<BinOp>(inst.m_Op);
                if (k_Bop == BinOp::SDiv || k_Bop == BinOp::ExactSDiv || k_Bop == BinOp::UDiv || k_Bop == BinOp::SRem ||
                    k_Bop == BinOp::URem)
                {
                    hasAnyCall = true;
                    needsI128RtTemps = true;
                }
            }
            else if (inst.m_Kind == InstKind::Cast)
            {
                const auto k_Cop = static_cast<CastOp>(inst.m_Op);
                if (((k_Cop == CastOp::SIToFP || k_Cop == CastOp::UIToFP) && IsI128(inst.m_Type2)) ||
                    ((k_Cop == CastOp::FPToSI || k_Cop == CastOp::FPToUI) && IsI128(inst.m_Type)))
                {
                    hasAnyCall = true;
                    needsI128RtTemps = true;
                }
            }
        }
    }
    if (needsI128RtTemps && m_Environment.m_IsWindows)
    {
        m_I128TmpA = k_AllocSlot(16, 16);
        m_I128TmpB = k_AllocSlot(16, 16);
    }
    if (hasAnyCall && m_Environment.m_IsWindows)
    {
        maxOutgoing = std::max<uint32_t>(maxOutgoing, 32);
    }

    const uint64_t k_TotalFrame = RoundUpU64(frameCursor + maxOutgoing, 16);
    if (k_TotalFrame > (uint64_t{1} << 29U))
    {
        FailUnsupported("total stack frame too large");
        return 0;
    }
    return k_TotalFrame;
}

void FunctionEncoder::EmitPrologue(uint64_t totalFrame)
{
    // Emit prologue (Win64: 6-byte `push rbp; push rdi; push rsi; mov rbp, rsp`
    // matches
    //    `.xdata` UNWIND_INFO and keeps RBP 16-byte aligned; Linux: `push rbp;
    //    mov rbp, rsp`).
    m_Assembler.Push(Reg::Rbp);
    if (m_Environment.m_IsWindows)
    {
        m_Assembler.Push(Reg::Rdi);
        m_Assembler.Push(Reg::Rsi);
    }
    m_Assembler.MovR64R64(Reg::Rbp, Reg::Rsp);
    if (totalFrame >= 4096)
    {
        if (m_Environment.m_IsWindows)
        {
            m_Assembler.MovImm64(Reg::Rax, totalFrame);
            m_Assembler.CallSym(m_Environment.m_IsWindowsGnu ? "___chkstk_ms" : "__chkstk");
            m_Assembler.SubRr(8, Reg::Rsp, Reg::Rax);
        }
        else
        {
            // Inline page-probe loop for Linux (matching LLVM
            // probe-stack=inline-asm).
            const uint32_t k_ProbeLoop = m_Assembler.NewLabel();
            const uint32_t k_ProbeDone = m_Assembler.NewLabel();
            m_Assembler.MovImm64(Reg::R11, totalFrame);
            m_Assembler.Bind(k_ProbeLoop);
            m_Assembler.CmpR64Imm32(Reg::R11, 4096);
            m_Assembler.Jcc(Cc::CcB, k_ProbeDone);
            m_Assembler.SubR64Imm32(Reg::Rsp, 4096);
            m_Assembler.OrMem64Imm8(Reg::Rsp, 0, 0);
            m_Assembler.SubR64Imm32(Reg::R11, 4096);
            m_Assembler.Jmp(k_ProbeLoop);
            m_Assembler.Bind(k_ProbeDone);
            m_Assembler.SubRr(8, Reg::Rsp, Reg::R11);
            m_Assembler.OrMem64Imm8(Reg::Rsp, 0, 0);
        }
    }
    else if (totalFrame > 0)
    {
        m_Assembler.SubR64Imm32(Reg::Rsp, static_cast<int32_t>(totalFrame));
    }

    // Spill all incoming parameters into their stack slots!
    const auto k_InPlanRes = PlanCallAbi(m_Environment.m_Types, m_Function.m_Callee, m_Environment.m_IsWindows);
    if (!k_InPlanRes)
    {
        FailUnsupported(k_InPlanRes.error());
        return;
    }
    const auto& inPlan = *k_InPlanRes;
    for (const auto& leaf : inPlan.m_Leaves)
    {
        const uint32_t k_Pval = m_Function.m_ParamVals[leaf.m_ParamIndex];
        const int32_t k_DestDisp = -m_Function.m_Vals[k_Pval].m_RbpOff + static_cast<int32_t>(leaf.m_FieldOffset);
        if (leaf.m_InReg)
        {
            if (leaf.m_IsFp)
            {
                m_Assembler.MovfpStore(leaf.m_Type->m_Kind == IrTypeNode::Kind::Double, Reg::Rbp, k_DestDisp,
                                       static_cast<Xmm>(leaf.m_Reg));
            }
            else if (leaf.m_Type->m_Kind == IrTypeNode::Kind::Int && leaf.m_Type->m_Bits == 1)
            {
                m_Assembler.MovR64R64(Reg::Rax, static_cast<Reg>(leaf.m_Reg));
                m_Assembler.AndR64Imm32(Reg::Rax, 1);
                m_Assembler.StoreMem(1, Reg::Rbp, k_DestDisp, Reg::Rax);
            }
            else
            {
                m_Assembler.StoreMem(ValBytes(leaf.m_Type), Reg::Rbp, k_DestDisp, static_cast<Reg>(leaf.m_Reg));
            }
        }
        else
        {
            // Win64: [RBP+0]=RSI, +8=RDI, +16=RBP, +24=retaddr, +32..+63=shadow,
            // +64=arg5. SysV:  [RBP+0]=RBP, +8=retaddr, +16=stack arg0.
            const int32_t k_CallerDisp = (m_Environment.m_IsWindows ? 64 : 16) + leaf.m_StackSlot * 8;
            if (leaf.m_IsFp)
            {
                m_Assembler.MovfpLoad(leaf.m_Type->m_Kind == IrTypeNode::Kind::Double, Xmm::Xmm0, Reg::Rbp,
                                      k_CallerDisp);
                m_Assembler.MovfpStore(leaf.m_Type->m_Kind == IrTypeNode::Kind::Double, Reg::Rbp, k_DestDisp,
                                       Xmm::Xmm0);
            }
            else
            {
                m_Assembler.LoadMem(ValBytes(leaf.m_Type), Reg::Rax, Reg::Rbp, k_CallerDisp);
                if (leaf.m_Type->m_Kind == IrTypeNode::Kind::Int && leaf.m_Type->m_Bits == 1)
                {
                    m_Assembler.AndR64Imm32(Reg::Rax, 1);
                }
                m_Assembler.StoreMem(ValBytes(leaf.m_Type), Reg::Rbp, k_DestDisp, Reg::Rax);
            }
        }
    }

    // Emit entry-block frame_stores
    for (size_t i = 0; i < m_Function.m_FrameStores.size(); ++i)
    {
        const Ref k_Val = m_Function.m_FrameStores[i].first;
        const Ref k_Dest = m_Function.m_FrameStores[i].second;
        const IrType k_StTy = m_Function.m_FrameStoreTypes[i];
        LoadScalarGpr(k_Dest, m_Environment.m_Types.Ptr(), Reg::R9);
        StoreValToMem(k_Val, k_StTy, Reg::R9, 0);
    }
}

} // namespace Agni::X64
