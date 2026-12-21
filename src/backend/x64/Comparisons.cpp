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
        LoadI128(inst.m_A, Reg::Rax, Reg::Rdx);
        LoadI128(inst.m_B, Reg::Rcx, Reg::R8);
        if (k_Pred == Pred::Eq || k_Pred == Pred::Ne)
        {
            m_Assembler.XorRr(8, Reg::Rax, Reg::Rcx);
            m_Assembler.XorRr(8, Reg::Rdx, Reg::R8);
            m_Assembler.OrRr(8, Reg::Rax, Reg::Rdx);
            m_Assembler.Setcc(k_Pred == Pred::Eq ? Cc::CcE : Cc::CcNe, Reg::Rax);
        }
        else
        {
            Cc hiCc = Cc::CcL;
            Cc loCc = Cc::CcB;
            switch (k_Pred)
            {
            case Pred::Slt:
                hiCc = Cc::CcL;
                loCc = Cc::CcB;
                break;
            case Pred::Sle:
                hiCc = Cc::CcL;
                loCc = Cc::CcBe;
                break;
            case Pred::Sgt:
                hiCc = Cc::CcG;
                loCc = Cc::CcA;
                break;
            case Pred::Sge:
                hiCc = Cc::CcG;
                loCc = Cc::CcAe;
                break;
            case Pred::Ult:
                hiCc = Cc::CcB;
                loCc = Cc::CcB;
                break;
            case Pred::Ule:
                hiCc = Cc::CcB;
                loCc = Cc::CcBe;
                break;
            case Pred::Ugt:
                hiCc = Cc::CcA;
                loCc = Cc::CcA;
                break;
            case Pred::Uge:
                hiCc = Cc::CcA;
                loCc = Cc::CcAe;
                break;
            case Pred::Eq:
            case Pred::Ne:
                break;
            }
            const uint32_t k_HiEq = m_Assembler.NewLabel();
            const uint32_t k_Done = m_Assembler.NewLabel();
            m_Assembler.CmpRr(8, Reg::Rdx, Reg::R8);
            m_Assembler.Jcc(Cc::CcE, k_HiEq);
            m_Assembler.Setcc(hiCc, Reg::Rax);
            m_Assembler.Jmp(k_Done);
            m_Assembler.Bind(k_HiEq);
            m_Assembler.CmpRr(8, Reg::Rax, Reg::Rcx);
            m_Assembler.Setcc(loCc, Reg::Rax);
            m_Assembler.Bind(k_Done);
        }
        StoreSlotGpr(inst.m_Result, m_Environment.m_Types.I1(), Reg::Rax);
        return;
    }
    const unsigned k_B = ValBytes(inst.m_Type);
    LoadScalarGpr(inst.m_A, inst.m_Type, Reg::Rax);
    LoadScalarGpr(inst.m_B, inst.m_Type, Reg::Rcx);
    if (inst.m_Type->m_Kind == IrTypeNode::Kind::Int && inst.m_Type->m_Bits == 1)
    {
        m_Assembler.AndR64Imm32(Reg::Rax, 1);
        m_Assembler.AndR64Imm32(Reg::Rcx, 1);
        if (k_Pred == Pred::Slt || k_Pred == Pred::Sle || k_Pred == Pred::Sgt || k_Pred == Pred::Sge)
        {
            m_Assembler.NegR64(Reg::Rax);
            m_Assembler.NegR64(Reg::Rcx);
        }
    }
    m_Assembler.CmpRr(k_B, Reg::Rax, Reg::Rcx);
    Cc cc = Cc::CcE;
    switch (k_Pred)
    {
    case Pred::Eq:
        cc = Cc::CcE;
        break;
    case Pred::Ne:
        cc = Cc::CcNe;
        break;
    case Pred::Slt:
        cc = Cc::CcL;
        break;
    case Pred::Sle:
        cc = Cc::CcLe;
        break;
    case Pred::Sgt:
        cc = Cc::CcG;
        break;
    case Pred::Sge:
        cc = Cc::CcGe;
        break;
    case Pred::Ult:
        cc = Cc::CcB;
        break;
    case Pred::Ule:
        cc = Cc::CcBe;
        break;
    case Pred::Ugt:
        cc = Cc::CcA;
        break;
    case Pred::Uge:
        cc = Cc::CcAe;
        break;
    }
    m_Assembler.Setcc(cc, Reg::Rax);
    StoreSlotGpr(inst.m_Result, m_Environment.m_Types.I1(), Reg::Rax);
}

void FunctionEncoder::EmitFCmp(const FastInst& inst)
{
    const bool k_IsF64 = inst.m_Type->m_Kind == IrTypeNode::Kind::Double;
    LoadFpXmm(inst.m_A, k_IsF64, Xmm::Xmm0, Reg::Rax);
    LoadFpXmm(inst.m_B, k_IsF64, Xmm::Xmm1, Reg::Rax);
    switch (static_cast<FPred>(inst.m_Op))
    {
    case FPred::Oeq:
        m_Assembler.Ucomi(k_IsF64, Xmm::Xmm0, Xmm::Xmm1);
        m_Assembler.Setcc(Cc::CcNp, Reg::Rax);
        m_Assembler.Setcc(Cc::CcE, Reg::Rcx);
        m_Assembler.AndRr(1, Reg::Rax, Reg::Rcx);
        break;
    case FPred::Une:
        m_Assembler.Ucomi(k_IsF64, Xmm::Xmm0, Xmm::Xmm1);
        m_Assembler.Setcc(Cc::CcP, Reg::Rax);
        m_Assembler.Setcc(Cc::CcNe, Reg::Rcx);
        m_Assembler.OrRr(1, Reg::Rax, Reg::Rcx);
        break;
    case FPred::Ogt:
        m_Assembler.Ucomi(k_IsF64, Xmm::Xmm0, Xmm::Xmm1);
        m_Assembler.Setcc(Cc::CcA, Reg::Rax);
        break;
    case FPred::Oge:
        m_Assembler.Ucomi(k_IsF64, Xmm::Xmm0, Xmm::Xmm1);
        m_Assembler.Setcc(Cc::CcAe, Reg::Rax);
        break;
    case FPred::Olt:
        m_Assembler.Ucomi(k_IsF64, Xmm::Xmm1, Xmm::Xmm0);
        m_Assembler.Setcc(Cc::CcA, Reg::Rax);
        break;
    case FPred::Ole:
        m_Assembler.Ucomi(k_IsF64, Xmm::Xmm1, Xmm::Xmm0);
        m_Assembler.Setcc(Cc::CcAe, Reg::Rax);
        break;
    case FPred::Uno:
        m_Assembler.Ucomi(k_IsF64, Xmm::Xmm0, Xmm::Xmm1);
        m_Assembler.Setcc(Cc::CcP, Reg::Rax);
        break;
    }
    StoreSlotGpr(inst.m_Result, m_Environment.m_Types.I1(), Reg::Rax);
}

} // namespace Agni::X64
