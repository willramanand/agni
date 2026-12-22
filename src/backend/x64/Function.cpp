#include "backend/x64/Function.hpp"

#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "backend/x64/Abi.hpp"
#include "backend/x64/FunctionEncoder.hpp"
#include "backend/x64/FunctionIr.hpp"
#include "backend/x64/Registers.hpp"
#include "backend/x64/ValueTypes.hpp"
#include "ir/Builder.hpp"

namespace Agni::X64
{

using Lowering::AtomicOrder;
using Lowering::IrTypeNode;

void FunctionEncoder::EmitInstruction(const FastInst& inst, uint32_t bi)
{
    switch (inst.m_Kind)
    {
    case InstKind::Load:
    {
        LoadScalarGpr(inst.m_A, m_Environment.m_Types.Ptr(), Reg::R9);
        if (IsFpType(inst.m_Type))
        {
            const bool k_IsF64 = inst.m_Type->m_Kind == IrTypeNode::Kind::Double;
            m_Assembler.MovfpLoad(k_IsF64, Xmm::Xmm0, Reg::R9, 0);
            StoreSlotFp(inst.m_Result, k_IsF64, Xmm::Xmm0);
        }
        else if (IsI128(inst.m_Type))
        {
            m_Assembler.LoadMem(8, Reg::Rax, Reg::R9, 0);
            m_Assembler.LoadMem(8, Reg::Rdx, Reg::R9, 8);
            StoreSlotI128(inst.m_Result, Reg::Rax, Reg::Rdx);
        }
        else if (IsScalarType(inst.m_Type))
        {
            m_Assembler.LoadMem(ValBytes(inst.m_Type), Reg::Rax, Reg::R9, 0);
            StoreSlotGpr(inst.m_Result, inst.m_Type, Reg::Rax);
        }
        else
        {
            const uint64_t k_Sz = m_Environment.m_Types.AllocSize(inst.m_Type);
            m_Assembler.LeaMem(Reg::R10, Reg::Rbp, -m_Function.m_Vals[inst.m_Result].m_RbpOff);
            EmitCopyBytes(Reg::R10, Reg::R9, k_Sz);
        }
        break;
    }
    case InstKind::Store:
    {
        LoadScalarGpr(inst.m_B, m_Environment.m_Types.Ptr(), Reg::R9);
        StoreValToMem(inst.m_A, inst.m_Type, Reg::R9, 0);
        break;
    }
    case InstKind::AtomicLoad:
    {
        const unsigned k_B = ValBytes(inst.m_Type);
        LoadScalarGpr(inst.m_A, m_Environment.m_Types.Ptr(), Reg::R9);
        // On x86-64 TSO, naturally aligned MOV provides Acquire/SeqCst load
        // semantics when paired with locked/XCHG SeqCst stores.
        m_Assembler.LoadMem(k_B, Reg::Rax, Reg::R9, 0);
        StoreSlotGpr(inst.m_Result, inst.m_Type, Reg::Rax);
        break;
    }
    case InstKind::AtomicStore:
    {
        const unsigned k_B = ValBytes(inst.m_Type);
        const auto k_Order = static_cast<AtomicOrder>(inst.m_Op);
        LoadScalarGpr(inst.m_A, inst.m_Type, Reg::Rax);
        LoadScalarGpr(inst.m_B, m_Environment.m_Types.Ptr(), Reg::R9);
        if (k_Order == AtomicOrder::SeqCst)
        {
            m_Assembler.XchgMemR(k_B, Reg::R9, 0, Reg::Rax); // implicitly locked full barrier
        }
        else
        {
            m_Assembler.StoreMem(k_B, Reg::R9, 0, Reg::Rax);
        }
        break;
    }
    case InstKind::AtomicRmw:
        EmitAtomicRmw(inst);
        break;
    case InstKind::CmpXchg:
    {
        const unsigned k_B = ValBytes(inst.m_Type2);
        LoadScalarGpr(inst.m_A, m_Environment.m_Types.Ptr(), Reg::R9);
        LoadScalarGpr(inst.m_B, inst.m_Type2, Reg::Rax);
        LoadScalarGpr(inst.m_C, inst.m_Type2, Reg::Rcx);
        m_Assembler.LockCmpxchgMemR(k_B, Reg::R9, 0, Reg::Rcx);
        m_Assembler.Setcc(Cc::CcE, Reg::Rdx);
        const int32_t k_DstOff = m_Function.m_Vals[inst.m_Result].m_RbpOff;
        const auto k_OkOff = PhysicalFieldOffset(m_Environment.m_Types, inst.m_Type, 1);
        if (!k_OkOff)
        {
            FailUnsupported(k_OkOff.error());
            return;
        }
        m_Assembler.StoreMem(k_B, Reg::Rbp, -k_DstOff, Reg::Rax);
        m_Assembler.StoreMem(1, Reg::Rbp, -k_DstOff + static_cast<int32_t>(*k_OkOff), Reg::Rdx);
        break;
    }
    case InstKind::Fence:
    {
        const bool k_SingleThread = inst.m_Target1 != 0;
        const auto k_Order = static_cast<AtomicOrder>(inst.m_Op);
        if (!k_SingleThread && k_Order == AtomicOrder::SeqCst)
        {
            m_Assembler.Mfence();
        }
        break;
    }
    case InstKind::SpinLoop:
        m_Assembler.Pause();
        break;
    case InstKind::Gep:
        EmitGep(inst);
        break;
    case InstKind::ICmp:
        EmitICmp(inst);
        break;
    case InstKind::FCmp:
        EmitFCmp(inst);
        break;
    case InstKind::Select:
    {
        LoadScalarGpr(inst.m_A, m_Environment.m_Types.I1(), Reg::Rax);
        const uint32_t k_TakeB = m_Assembler.NewLabel();
        const uint32_t k_Done = m_Assembler.NewLabel();
        m_Assembler.TestR8Imm8(Reg::Rax, 1);
        m_Assembler.Jcc(Cc::CcE, k_TakeB);
        StoreValToMem(inst.m_B, inst.m_Type, Reg::Rbp, -m_Function.m_Vals[inst.m_Result].m_RbpOff);
        m_Assembler.Jmp(k_Done);
        m_Assembler.Bind(k_TakeB);
        StoreValToMem(inst.m_C, inst.m_Type, Reg::Rbp, -m_Function.m_Vals[inst.m_Result].m_RbpOff);
        m_Assembler.Bind(k_Done);
        break;
    }
    case InstKind::Binary:
        EmitBinary(inst);
        break;
    case InstKind::FNeg:
    {
        const bool k_IsF64 = inst.m_Type->m_Kind == IrTypeNode::Kind::Double;
        const unsigned k_B = k_IsF64 ? 8U : 4U;
        LoadScalarGpr(inst.m_A, inst.m_Type, Reg::Rax);
        m_Assembler.MovImm64(Reg::Rcx, k_IsF64 ? 0x8000000000000000ULL : 0x80000000ULL);
        m_Assembler.XorRr(k_B, Reg::Rax, Reg::Rcx);
        StoreSlotGpr(inst.m_Result, inst.m_Type, Reg::Rax);
        break;
    }
    case InstKind::Cast:
        EmitCast(inst);
        break;
    case InstKind::Extract:
    {
        const auto k_Foff = PhysicalFieldOffset(m_Environment.m_Types, inst.m_Type2, inst.m_Op);
        if (!k_Foff)
        {
            FailUnsupported(k_Foff.error());
            return;
        }
        const uint64_t k_Fsz = m_Environment.m_Types.AllocSize(inst.m_Type);
        if (k_Fsz == 0)
        {
            break;
        }
        const auto& aggV = m_Function.m_Vals[DecodeIdx(inst.m_A)];
        if (aggV.m_Kind == ValKind::Poison)
        {
            m_Assembler.LeaMem(Reg::R10, Reg::Rbp, -m_Function.m_Vals[inst.m_Result].m_RbpOff);
            EmitZeroBytes(Reg::R10, k_Fsz);
        }
        else
        {
            m_Assembler.LeaMem(Reg::R10, Reg::Rbp, -m_Function.m_Vals[inst.m_Result].m_RbpOff);
            m_Assembler.LeaMem(Reg::R11, Reg::Rbp, -aggV.m_RbpOff + static_cast<int32_t>(*k_Foff));
            EmitCopyBytes(Reg::R10, Reg::R11, k_Fsz);
        }
        break;
    }
    case InstKind::Insert:
    {
        const uint64_t k_AggSz = m_Environment.m_Types.AllocSize(inst.m_Type);
        const int32_t k_DstOff = m_Function.m_Vals[inst.m_Result].m_RbpOff;
        const auto& aggV = m_Function.m_Vals[DecodeIdx(inst.m_A)];
        if (aggV.m_Kind == ValKind::Poison)
        {
            m_Assembler.LeaMem(Reg::R10, Reg::Rbp, -k_DstOff);
            EmitZeroBytes(Reg::R10, k_AggSz);
        }
        else if (k_AggSz > 0)
        {
            m_Assembler.LeaMem(Reg::R10, Reg::Rbp, -k_DstOff);
            m_Assembler.LeaMem(Reg::R11, Reg::Rbp, -aggV.m_RbpOff);
            EmitCopyBytes(Reg::R10, Reg::R11, k_AggSz);
        }
        const auto k_Foff = PhysicalFieldOffset(m_Environment.m_Types, inst.m_Type, inst.m_Op);
        if (!k_Foff)
        {
            FailUnsupported(k_Foff.error());
            return;
        }
        StoreValToMem(inst.m_C, inst.m_Type2, Reg::Rbp, -k_DstOff + static_cast<int32_t>(*k_Foff));
        break;
    }
    case InstKind::Call:
    {
        const std::string k_Sym = Lowering::SymbolOf(inst.m_Callee);
        if (k_Sym.starts_with("llvm."))
        {
            EmitIntrinsic(inst);
        }
        else
        {
            EmitCall(inst, false);
        }
        break;
    }
    case InstKind::CallIndirect:
    {
        EmitCall(inst, true);
        break;
    }
    case InstKind::Br:
    {
        EmitPhiCopies(bi, inst.m_Target1);
        if (inst.m_Target1 != bi + 1)
        {
            m_Assembler.Jmp(m_BlockLabels[inst.m_Target1]);
        }
        break;
    }
    case InstKind::CondBr:
    {
        LoadScalarGpr(inst.m_A, m_Environment.m_Types.I1(), Reg::Rax);
        m_Assembler.TestR8Imm8(Reg::Rax, 1);
        const bool k_YesPhi = HasPhiCopies(bi, inst.m_Target1);
        const bool k_NoPhi = HasPhiCopies(bi, inst.m_Target2);
        if (!k_YesPhi && !k_NoPhi)
        {
            m_Assembler.Jcc(Cc::CcNe, m_BlockLabels[inst.m_Target1]);
            if (inst.m_Target2 != bi + 1)
            {
                m_Assembler.Jmp(m_BlockLabels[inst.m_Target2]);
            }
        }
        else
        {
            const uint32_t k_NoTramp = m_Assembler.NewLabel();
            m_Assembler.Jcc(Cc::CcE, k_NoTramp);
            EmitPhiCopies(bi, inst.m_Target1);
            m_Assembler.Jmp(m_BlockLabels[inst.m_Target1]);
            m_Assembler.Bind(k_NoTramp);
            EmitPhiCopies(bi, inst.m_Target2);
            if (inst.m_Target2 != bi + 1)
            {
                m_Assembler.Jmp(m_BlockLabels[inst.m_Target2]);
            }
        }
        break;
    }
    case InstKind::Switch:
        EmitSwitch(inst, bi);
        break;
    case InstKind::Ret:
        EmitRet(inst);
        break;
    case InstKind::RetVoid:
    {
        if (m_Function.m_Callee.m_Sret)
        {
            // Return sret pointer in RAX (matches Win64 & SysV sret ABI).
            m_Assembler.LoadMem(8, Reg::Rax, Reg::Rbp, -m_Function.m_Vals[m_Function.m_ParamVals[0]].m_RbpOff);
        }
        m_Assembler.Jmp(m_EpilogueLabel);
        break;
    }
    case InstKind::Unreachable:
    {
        m_Assembler.Ud2();
        break;
    }
    }
}

auto FunctionEncoder::Encode() -> EncodedFunction
{
    const auto k_FrameSize = PlanFrame();
    if (HasError())
    {
        return {{}, {}, {}, m_Error.empty() ? m_Assembler.Error() : m_Error};
    }
    EmitPrologue(k_FrameSize);
    if (HasError())
    {
        return {{}, {}, {}, m_Error.empty() ? m_Assembler.Error() : m_Error};
    }
    // Allocate assembler labels for every basic block
    m_BlockLabels.resize(m_Function.m_Blocks.size());
    for (size_t b = 0; b < m_Function.m_Blocks.size(); ++b)
    {
        m_BlockLabels[b] = m_Assembler.NewLabel();
    }

    m_EpilogueLabel = m_Assembler.NewLabel();
    const auto k_ReturnPlanRes = PlanReturnAbi(m_Environment.m_Types, m_Function.m_Callee);
    if (!k_ReturnPlanRes)
    {
        FailUnsupported(k_ReturnPlanRes.error());
        return {{}, {}, {}, m_Error};
    }
    m_ReturnPlan = *k_ReturnPlanRes;
    // Emit each basic block (collecting --debug=lines entries if enabled)
    std::vector<DbgLineEntry> fnLines;
    if (m_Environment.m_DebugLines && m_Function.m_HasDebug)
    {
        if (m_Function.m_IsArtificial)
        {
            fnLines.push_back(DbgLineEntry{0U, 0U, 0U});
        }
        else if (m_Function.m_DbgLine > 0)
        {
            fnLines.push_back(DbgLineEntry{0U, m_Function.m_DbgLine, 1U});
        }
    }
    for (uint32_t bi = 0; bi < static_cast<uint32_t>(m_Function.m_Blocks.size()); ++bi)
    {
        m_Assembler.Bind(m_BlockLabels[bi]);
        const auto& blk = m_Function.m_Blocks[bi];
        for (const auto& inst : blk.m_Insts)
        {
            const uint32_t k_InstStartOff = static_cast<uint32_t>(m_Assembler.Code().size());
            EmitInstruction(inst, bi);
            if (HasError())
            {
                return {{}, {}, {}, m_Error.empty() ? m_Assembler.Error() : m_Error};
            }
            const uint32_t k_InstEndOff = static_cast<uint32_t>(m_Assembler.Code().size());
            if (m_Environment.m_DebugLines && m_Function.m_HasDebug && !m_Function.m_IsArtificial &&
                inst.m_DbgLine > 0 && k_InstEndOff > k_InstStartOff)
            {
                if (fnLines.empty() || fnLines.back().m_Line != inst.m_DbgLine || fnLines.back().m_Col != inst.m_DbgCol)
                {
                    if (!fnLines.empty() && fnLines.back().m_Offset == k_InstStartOff)
                    {
                        fnLines.back().m_Line = inst.m_DbgLine;
                        fnLines.back().m_Col = inst.m_DbgCol;
                    }
                    else
                    {
                        fnLines.push_back(DbgLineEntry{k_InstStartOff, inst.m_DbgLine, inst.m_DbgCol});
                    }
                }
            }
        }
    }

    // Emit epilogue
    m_Assembler.Bind(m_EpilogueLabel);
    m_Assembler.MovR64R64(Reg::Rsp, Reg::Rbp);
    if (m_Environment.m_IsWindows)
    {
        m_Assembler.Pop(Reg::Rsi);
        m_Assembler.Pop(Reg::Rdi);
    }
    m_Assembler.Pop(Reg::Rbp);
    m_Assembler.Ret();

    if (const auto k_Finalized = m_Assembler.FinalizeLabels(); !k_Finalized)
    {
        FailUnsupported(k_Finalized.error());
        return {{}, {}, {}, m_Error};
    }
    if (HasError())
    {
        return {{}, {}, {}, m_Error.empty() ? m_Assembler.Error() : m_Error};
    }

    return {std::move(m_Assembler.Code()), std::move(m_Assembler.Relocs()), std::move(fnLines), {}};
}

auto EncodeFunction(FastFunc& fn, FunctionEnvironment environment) -> EncodedFunction
{
    return FunctionEncoder(fn, environment).Encode();
}

} // namespace Agni::X64
