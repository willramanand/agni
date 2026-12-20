#include <cstdint>

#include "backend/x64/Abi.hpp"
#include "backend/x64/Function.hpp"
#include "backend/x64/FunctionEncoder.hpp"
#include "backend/x64/FunctionIr.hpp"
#include "backend/x64/Registers.hpp"
#include "backend/x64/ValueTypes.hpp"
#include "ir/Builder.hpp"

namespace Agni::X64
{

using Lowering::FPred;
using Lowering::IrTypeNode;
using Lowering::Pred;

void FunctionEncoder::EmitICmp(const FastInst& inst)
{
    const auto k_Pred = static_cast<Pred>(inst.m_Op);
    if (IsI128(inst.m_Type))
    {
        LoadI128(inst.m_A, Rax, Rdx);
        LoadI128(inst.m_B, Rcx, R8);
        if (k_Pred == Pred::Eq || k_Pred == Pred::Ne)
        {
            m_Assembler.XorRr(8, Rax, Rcx);
            m_Assembler.XorRr(8, Rdx, R8);
            m_Assembler.OrRr(8, Rax, Rdx);
            m_Assembler.Setcc(k_Pred == Pred::Eq ? CcE : CcNe, Rax);
        }
        else
        {
            Cc hiCc = CcL;
            Cc loCc = CcB;
            switch (k_Pred)
            {
            case Pred::Slt:
                hiCc = CcL;
                loCc = CcB;
                break;
            case Pred::Sle:
                hiCc = CcL;
                loCc = CcBe;
                break;
            case Pred::Sgt:
                hiCc = CcG;
                loCc = CcA;
                break;
            case Pred::Sge:
                hiCc = CcG;
                loCc = CcAe;
                break;
            case Pred::Ult:
                hiCc = CcB;
                loCc = CcB;
                break;
            case Pred::Ule:
                hiCc = CcB;
                loCc = CcBe;
                break;
            case Pred::Ugt:
                hiCc = CcA;
                loCc = CcA;
                break;
            case Pred::Uge:
                hiCc = CcA;
                loCc = CcAe;
                break;
            default:
                break;
            }
            const uint32_t k_HiEq = m_Assembler.NewLabel();
            const uint32_t k_Done = m_Assembler.NewLabel();
            m_Assembler.CmpRr(8, Rdx, R8);
            m_Assembler.Jcc(CcE, k_HiEq);
            m_Assembler.Setcc(hiCc, Rax);
            m_Assembler.Jmp(k_Done);
            m_Assembler.Bind(k_HiEq);
            m_Assembler.CmpRr(8, Rax, Rcx);
            m_Assembler.Setcc(loCc, Rax);
            m_Assembler.Bind(k_Done);
        }
        StoreSlotGpr(inst.m_Result, m_Environment.m_Types.I1(), Rax);
        return;
    }
    const unsigned k_B = ValBytes(inst.m_Type);
    LoadScalarGpr(inst.m_A, inst.m_Type, Rax);
    LoadScalarGpr(inst.m_B, inst.m_Type, Rcx);
    if (inst.m_Type->m_Kind == IrTypeNode::Kind::Int && inst.m_Type->m_Bits == 1)
    {
        m_Assembler.AndR64Imm32(Rax, 1);
        m_Assembler.AndR64Imm32(Rcx, 1);
        if (k_Pred == Pred::Slt || k_Pred == Pred::Sle || k_Pred == Pred::Sgt || k_Pred == Pred::Sge)
        {
            m_Assembler.NegR64(Rax);
            m_Assembler.NegR64(Rcx);
        }
    }
    m_Assembler.CmpRr(k_B, Rax, Rcx);
    Cc cc = CcE;
    switch (k_Pred)
    {
    case Pred::Eq:
        cc = CcE;
        break;
    case Pred::Ne:
        cc = CcNe;
        break;
    case Pred::Slt:
        cc = CcL;
        break;
    case Pred::Sle:
        cc = CcLe;
        break;
    case Pred::Sgt:
        cc = CcG;
        break;
    case Pred::Sge:
        cc = CcGe;
        break;
    case Pred::Ult:
        cc = CcB;
        break;
    case Pred::Ule:
        cc = CcBe;
        break;
    case Pred::Ugt:
        cc = CcA;
        break;
    case Pred::Uge:
        cc = CcAe;
        break;
    }
    m_Assembler.Setcc(cc, Rax);
    StoreSlotGpr(inst.m_Result, m_Environment.m_Types.I1(), Rax);
}

void FunctionEncoder::EmitFCmp(const FastInst& inst)
{
    const bool k_IsF64 = inst.m_Type->m_Kind == IrTypeNode::Kind::Double;
    LoadFpXmm(inst.m_A, k_IsF64, Xmm0, Rax);
    LoadFpXmm(inst.m_B, k_IsF64, Xmm1, Rax);
    switch (static_cast<FPred>(inst.m_Op))
    {
    case FPred::Oeq:
        m_Assembler.Ucomi(k_IsF64, Xmm0, Xmm1);
        m_Assembler.Setcc(CcNp, Rax);
        m_Assembler.Setcc(CcE, Rcx);
        m_Assembler.AndRr(1, Rax, Rcx);
        break;
    case FPred::Une:
        m_Assembler.Ucomi(k_IsF64, Xmm0, Xmm1);
        m_Assembler.Setcc(CcP, Rax);
        m_Assembler.Setcc(CcNe, Rcx);
        m_Assembler.OrRr(1, Rax, Rcx);
        break;
    case FPred::Ogt:
        m_Assembler.Ucomi(k_IsF64, Xmm0, Xmm1);
        m_Assembler.Setcc(CcA, Rax);
        break;
    case FPred::Oge:
        m_Assembler.Ucomi(k_IsF64, Xmm0, Xmm1);
        m_Assembler.Setcc(CcAe, Rax);
        break;
    case FPred::Olt:
        m_Assembler.Ucomi(k_IsF64, Xmm1, Xmm0);
        m_Assembler.Setcc(CcA, Rax);
        break;
    case FPred::Ole:
        m_Assembler.Ucomi(k_IsF64, Xmm1, Xmm0);
        m_Assembler.Setcc(CcAe, Rax);
        break;
    case FPred::Uno:
        m_Assembler.Ucomi(k_IsF64, Xmm0, Xmm1);
        m_Assembler.Setcc(CcP, Rax);
        break;
    }
    StoreSlotGpr(inst.m_Result, m_Environment.m_Types.I1(), Rax);
}

} // namespace Agni::X64
