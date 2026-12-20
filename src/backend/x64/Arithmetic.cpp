#include <cstdint>
#include <string>

#include "backend/x64/Abi.hpp"
#include "backend/x64/Function.hpp"
#include "backend/x64/FunctionEncoder.hpp"
#include "backend/x64/FunctionIr.hpp"
#include "backend/x64/Registers.hpp"
#include "backend/x64/ValueTypes.hpp"
#include "ir/Builder.hpp"

namespace Agni::X64
{

using Lowering::BinOp;
using Lowering::IrTypeNode;

void FunctionEncoder::EmitBinary(const FastInst& inst)
{
    const auto k_Bop = static_cast<BinOp>(inst.m_Op);
    if (IsFpType(inst.m_Type))
    {
        const bool k_IsF64 = inst.m_Type->m_Kind == IrTypeNode::Kind::Double;
        LoadFpXmm(inst.m_A, k_IsF64, Xmm0, Rax);
        LoadFpXmm(inst.m_B, k_IsF64, Xmm1, Rax);
        uint8_t fpOp = 0x58U;
        if (k_Bop == BinOp::FSub)
        {
            fpOp = 0x5CU;
        }
        else if (k_Bop == BinOp::FMul)
        {
            fpOp = 0x59U;
        }
        else if (k_Bop == BinOp::FDiv)
        {
            fpOp = 0x5EU;
        }
        m_Assembler.FpBinop(k_IsF64, fpOp, Xmm0, Xmm1);
        StoreSlotFp(inst.m_Result, k_IsF64, Xmm0);
        return;
    }
    if (IsI128(inst.m_Type))
    {
        if (k_Bop == BinOp::SDiv || k_Bop == BinOp::ExactSDiv || k_Bop == BinOp::UDiv || k_Bop == BinOp::SRem ||
            k_Bop == BinOp::URem)
        {
            const char* rtSym = (k_Bop == BinOp::UDiv)   ? "__udivti3"
                                : (k_Bop == BinOp::URem) ? "__umodti3"
                                : (k_Bop == BinOp::SRem) ? "__modti3"
                                                         : "__divti3";
            if (m_Environment.m_IsWindows)
            {
                // Win64 clang_rt.builtins ABI: (&a in RCX, &b in RDX) -> XMM0!
                LoadI128(inst.m_A, Rax, Rdx);
                m_Assembler.StoreMem(8, Rbp, -m_I128TmpA, Rax);
                m_Assembler.StoreMem(8, Rbp, -m_I128TmpA + 8, Rdx);
                LoadI128(inst.m_B, Rax, Rdx);
                m_Assembler.StoreMem(8, Rbp, -m_I128TmpB, Rax);
                m_Assembler.StoreMem(8, Rbp, -m_I128TmpB + 8, Rdx);
                m_Assembler.LeaMem(Rcx, Rbp, -m_I128TmpA);
                m_Assembler.LeaMem(Rdx, Rbp, -m_I128TmpB);
                m_Assembler.CallSym(rtSym);
                m_Assembler.MovGprXmm(true, Rax, Xmm0);
                m_Assembler.Pshufd(Xmm0, Xmm0, 0xEEU);
                m_Assembler.MovGprXmm(true, Rdx, Xmm0);
                StoreSlotI128(inst.m_Result, Rax, Rdx);
            }
            else
            {
                // Linux SysV ABI: (RDI:RSI, RDX:RCX) -> RAX:RDX
                LoadI128(inst.m_A, Rdi, Rsi);
                LoadI128(inst.m_B, Rdx, Rcx);
                m_Assembler.CallSym(rtSym);
                StoreSlotI128(inst.m_Result, Rax, Rdx);
            }
            return;
        }
        if (k_Bop == BinOp::Mul)
        {
            LoadI128(inst.m_A, Rax, R8);
            LoadI128(inst.m_B, Rcx, R9);
            m_Assembler.ImulRr(8, R8, Rcx); // a_hi * b_lo
            m_Assembler.ImulRr(8, R9, Rax); // b_hi * a_lo
            m_Assembler.AddRr(8, R8, R9);
            m_Assembler.MulR(8, Rcx); // a_lo * b_lo -> RDX:RAX
            m_Assembler.AddRr(8, Rdx, R8);
            StoreSlotI128(inst.m_Result, Rax, Rdx);
            return;
        }
        LoadI128(inst.m_A, Rax, Rdx);
        LoadI128(inst.m_B, Rcx, R8);
        switch (k_Bop)
        {
        case BinOp::Add:
            m_Assembler.AddRr(8, Rax, Rcx);
            m_Assembler.AdcR64R64(Rdx, R8);
            break;
        case BinOp::Sub:
            m_Assembler.SubRr(8, Rax, Rcx);
            m_Assembler.SbbR64R64(Rdx, R8);
            break;
        case BinOp::And:
            m_Assembler.AndRr(8, Rax, Rcx);
            m_Assembler.AndRr(8, Rdx, R8);
            break;
        case BinOp::Or:
            m_Assembler.OrRr(8, Rax, Rcx);
            m_Assembler.OrRr(8, Rdx, R8);
            break;
        case BinOp::Xor:
            m_Assembler.XorRr(8, Rax, Rcx);
            m_Assembler.XorRr(8, Rdx, R8);
            break;
        case BinOp::Shl:
        {
            const uint32_t k_Ge64 = m_Assembler.NewLabel();
            const uint32_t k_Done = m_Assembler.NewLabel();
            m_Assembler.TestR8Imm8(Rcx, 64);
            m_Assembler.Jcc(CcNe, k_Ge64);
            m_Assembler.ShldR64R64Cl(Rdx, Rax);
            m_Assembler.ShiftCl(8, 4 /* SHL */, Rax);
            m_Assembler.Jmp(k_Done);
            m_Assembler.Bind(k_Ge64);
            m_Assembler.MovR64R64(Rdx, Rax);
            m_Assembler.ShiftCl(8, 4 /* SHL */, Rdx);
            m_Assembler.XorR32R32(Rax, Rax);
            m_Assembler.Bind(k_Done);
            break;
        }
        case BinOp::LShr:
        {
            const uint32_t k_Ge64 = m_Assembler.NewLabel();
            const uint32_t k_Done = m_Assembler.NewLabel();
            m_Assembler.TestR8Imm8(Rcx, 64);
            m_Assembler.Jcc(CcNe, k_Ge64);
            m_Assembler.ShrdR64R64Cl(Rax, Rdx);
            m_Assembler.ShiftCl(8, 5 /* SHR */, Rdx);
            m_Assembler.Jmp(k_Done);
            m_Assembler.Bind(k_Ge64);
            m_Assembler.MovR64R64(Rax, Rdx);
            m_Assembler.ShiftCl(8, 5 /* SHR */, Rax);
            m_Assembler.XorR32R32(Rdx, Rdx);
            m_Assembler.Bind(k_Done);
            break;
        }
        case BinOp::AShr:
        {
            const uint32_t k_Ge64 = m_Assembler.NewLabel();
            const uint32_t k_Done = m_Assembler.NewLabel();
            m_Assembler.TestR8Imm8(Rcx, 64);
            m_Assembler.Jcc(CcNe, k_Ge64);
            m_Assembler.ShrdR64R64Cl(Rax, Rdx);
            m_Assembler.ShiftCl(8, 7 /* SAR */, Rdx);
            m_Assembler.Jmp(k_Done);
            m_Assembler.Bind(k_Ge64);
            m_Assembler.MovR64R64(Rax, Rdx);
            m_Assembler.ShiftCl(8, 7 /* SAR */, Rax);
            m_Assembler.ShiftImm8(8, 7 /* SAR */, Rdx, 63);
            m_Assembler.Bind(k_Done);
            break;
        }
        default:
            FailUnsupported("unsupported i128 binary op");
            return;
        }
        StoreSlotI128(inst.m_Result, Rax, Rdx);
        return;
    }
    const unsigned k_B = ValBytes(inst.m_Type);
    LoadScalarGpr(inst.m_A, inst.m_Type, Rax);
    LoadScalarGpr(inst.m_B, inst.m_Type, Rcx);
    switch (k_Bop)
    {
    case BinOp::Add:
        m_Assembler.AddRr(k_B, Rax, Rcx);
        break;
    case BinOp::Sub:
        m_Assembler.SubRr(k_B, Rax, Rcx);
        break;
    case BinOp::Mul:
        m_Assembler.ImulRr(k_B, Rax, Rcx);
        break;
    case BinOp::SDiv:
    case BinOp::ExactSDiv:
        m_Assembler.Divmod(k_B, true, false, Rcx);
        break;
    case BinOp::UDiv:
        m_Assembler.Divmod(k_B, false, false, Rcx);
        break;
    case BinOp::SRem:
        m_Assembler.Divmod(k_B, true, true, Rcx);
        break;
    case BinOp::URem:
        m_Assembler.Divmod(k_B, false, true, Rcx);
        break;
    case BinOp::Shl:
        m_Assembler.ShiftCl(k_B, 4, Rax);
        break;
    case BinOp::LShr:
        m_Assembler.ShiftCl(k_B, 5, Rax);
        break;
    case BinOp::AShr:
        m_Assembler.ShiftCl(k_B, 7, Rax);
        break;
    case BinOp::And:
        m_Assembler.AndRr(k_B, Rax, Rcx);
        break;
    case BinOp::Or:
        m_Assembler.OrRr(k_B, Rax, Rcx);
        break;
    case BinOp::Xor:
        m_Assembler.XorRr(k_B, Rax, Rcx);
        break;
    default:
        FailUnsupported("unsupported binary op");
        return;
    }
    if (inst.m_Type->m_Kind == IrTypeNode::Kind::Int && inst.m_Type->m_Bits == 1)
    {
        m_Assembler.AndR64Imm32(Rax, 1);
    }
    StoreSlotGpr(inst.m_Result, inst.m_Type, Rax);
}

} // namespace Agni::X64
