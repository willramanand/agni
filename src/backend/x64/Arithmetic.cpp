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
        LoadFpXmm(inst.m_A, k_IsF64, Xmm::Xmm0, Reg::Rax);
        LoadFpXmm(inst.m_B, k_IsF64, Xmm::Xmm1, Reg::Rax);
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
        m_Assembler.FpBinop(k_IsF64, fpOp, Xmm::Xmm0, Xmm::Xmm1);
        StoreSlotFp(inst.m_Result, k_IsF64, Xmm::Xmm0);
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
                LoadI128(inst.m_A, Reg::Rax, Reg::Rdx);
                m_Assembler.StoreMem(8, Reg::Rbp, -m_I128TmpA, Reg::Rax);
                m_Assembler.StoreMem(8, Reg::Rbp, -m_I128TmpA + 8, Reg::Rdx);
                LoadI128(inst.m_B, Reg::Rax, Reg::Rdx);
                m_Assembler.StoreMem(8, Reg::Rbp, -m_I128TmpB, Reg::Rax);
                m_Assembler.StoreMem(8, Reg::Rbp, -m_I128TmpB + 8, Reg::Rdx);
                m_Assembler.LeaMem(Reg::Rcx, Reg::Rbp, -m_I128TmpA);
                m_Assembler.LeaMem(Reg::Rdx, Reg::Rbp, -m_I128TmpB);
                m_Assembler.CallSym(rtSym);
                m_Assembler.MovGprXmm(true, Reg::Rax, Xmm::Xmm0);
                m_Assembler.Pshufd(Xmm::Xmm0, Xmm::Xmm0, 0xEEU);
                m_Assembler.MovGprXmm(true, Reg::Rdx, Xmm::Xmm0);
                StoreSlotI128(inst.m_Result, Reg::Rax, Reg::Rdx);
            }
            else
            {
                // Linux SysV ABI: (RDI:RSI, RDX:RCX) -> RAX:RDX
                LoadI128(inst.m_A, Reg::Rdi, Reg::Rsi);
                LoadI128(inst.m_B, Reg::Rdx, Reg::Rcx);
                m_Assembler.CallSym(rtSym);
                StoreSlotI128(inst.m_Result, Reg::Rax, Reg::Rdx);
            }
            return;
        }
        if (k_Bop == BinOp::Mul)
        {
            LoadI128(inst.m_A, Reg::Rax, Reg::R8);
            LoadI128(inst.m_B, Reg::Rcx, Reg::R9);
            m_Assembler.ImulRr(8, Reg::R8, Reg::Rcx); // a_hi * b_lo
            m_Assembler.ImulRr(8, Reg::R9, Reg::Rax); // b_hi * a_lo
            m_Assembler.AddRr(8, Reg::R8, Reg::R9);
            m_Assembler.MulR(8, Reg::Rcx); // a_lo * b_lo -> RDX:RAX
            m_Assembler.AddRr(8, Reg::Rdx, Reg::R8);
            StoreSlotI128(inst.m_Result, Reg::Rax, Reg::Rdx);
            return;
        }
        LoadI128(inst.m_A, Reg::Rax, Reg::Rdx);
        LoadI128(inst.m_B, Reg::Rcx, Reg::R8);
        switch (k_Bop)
        {
        case BinOp::Add:
            m_Assembler.AddRr(8, Reg::Rax, Reg::Rcx);
            m_Assembler.AdcR64R64(Reg::Rdx, Reg::R8);
            break;
        case BinOp::Sub:
            m_Assembler.SubRr(8, Reg::Rax, Reg::Rcx);
            m_Assembler.SbbR64R64(Reg::Rdx, Reg::R8);
            break;
        case BinOp::And:
            m_Assembler.AndRr(8, Reg::Rax, Reg::Rcx);
            m_Assembler.AndRr(8, Reg::Rdx, Reg::R8);
            break;
        case BinOp::Or:
            m_Assembler.OrRr(8, Reg::Rax, Reg::Rcx);
            m_Assembler.OrRr(8, Reg::Rdx, Reg::R8);
            break;
        case BinOp::Xor:
            m_Assembler.XorRr(8, Reg::Rax, Reg::Rcx);
            m_Assembler.XorRr(8, Reg::Rdx, Reg::R8);
            break;
        case BinOp::Shl:
        {
            const uint32_t k_Ge64 = m_Assembler.NewLabel();
            const uint32_t k_Done = m_Assembler.NewLabel();
            m_Assembler.TestR8Imm8(Reg::Rcx, 64);
            m_Assembler.Jcc(Cc::CcNe, k_Ge64);
            m_Assembler.ShldR64R64Cl(Reg::Rdx, Reg::Rax);
            m_Assembler.ShiftCl(8, 4 /* SHL */, Reg::Rax);
            m_Assembler.Jmp(k_Done);
            m_Assembler.Bind(k_Ge64);
            m_Assembler.MovR64R64(Reg::Rdx, Reg::Rax);
            m_Assembler.ShiftCl(8, 4 /* SHL */, Reg::Rdx);
            m_Assembler.XorR32R32(Reg::Rax, Reg::Rax);
            m_Assembler.Bind(k_Done);
            break;
        }
        case BinOp::LShr:
        {
            const uint32_t k_Ge64 = m_Assembler.NewLabel();
            const uint32_t k_Done = m_Assembler.NewLabel();
            m_Assembler.TestR8Imm8(Reg::Rcx, 64);
            m_Assembler.Jcc(Cc::CcNe, k_Ge64);
            m_Assembler.ShrdR64R64Cl(Reg::Rax, Reg::Rdx);
            m_Assembler.ShiftCl(8, 5 /* SHR */, Reg::Rdx);
            m_Assembler.Jmp(k_Done);
            m_Assembler.Bind(k_Ge64);
            m_Assembler.MovR64R64(Reg::Rax, Reg::Rdx);
            m_Assembler.ShiftCl(8, 5 /* SHR */, Reg::Rax);
            m_Assembler.XorR32R32(Reg::Rdx, Reg::Rdx);
            m_Assembler.Bind(k_Done);
            break;
        }
        case BinOp::AShr:
        {
            const uint32_t k_Ge64 = m_Assembler.NewLabel();
            const uint32_t k_Done = m_Assembler.NewLabel();
            m_Assembler.TestR8Imm8(Reg::Rcx, 64);
            m_Assembler.Jcc(Cc::CcNe, k_Ge64);
            m_Assembler.ShrdR64R64Cl(Reg::Rax, Reg::Rdx);
            m_Assembler.ShiftCl(8, 7 /* SAR */, Reg::Rdx);
            m_Assembler.Jmp(k_Done);
            m_Assembler.Bind(k_Ge64);
            m_Assembler.MovR64R64(Reg::Rax, Reg::Rdx);
            m_Assembler.ShiftCl(8, 7 /* SAR */, Reg::Rax);
            m_Assembler.ShiftImm8(8, 7 /* SAR */, Reg::Rdx, 63);
            m_Assembler.Bind(k_Done);
            break;
        }
        case BinOp::Mul:
        case BinOp::SDiv:
        case BinOp::ExactSDiv:
        case BinOp::UDiv:
        case BinOp::SRem:
        case BinOp::URem:
        case BinOp::FAdd:
        case BinOp::FSub:
        case BinOp::FMul:
        case BinOp::FDiv:
            FailUnsupported("unsupported i128 binary op");
            return;
        }
        StoreSlotI128(inst.m_Result, Reg::Rax, Reg::Rdx);
        return;
    }
    const unsigned k_B = ValBytes(inst.m_Type);
    LoadScalarGpr(inst.m_A, inst.m_Type, Reg::Rax);
    LoadScalarGpr(inst.m_B, inst.m_Type, Reg::Rcx);
    switch (k_Bop)
    {
    case BinOp::Add:
        m_Assembler.AddRr(k_B, Reg::Rax, Reg::Rcx);
        break;
    case BinOp::Sub:
        m_Assembler.SubRr(k_B, Reg::Rax, Reg::Rcx);
        break;
    case BinOp::Mul:
        m_Assembler.ImulRr(k_B, Reg::Rax, Reg::Rcx);
        break;
    case BinOp::SDiv:
    case BinOp::ExactSDiv:
        m_Assembler.Divmod(k_B, true, false, Reg::Rcx);
        break;
    case BinOp::UDiv:
        m_Assembler.Divmod(k_B, false, false, Reg::Rcx);
        break;
    case BinOp::SRem:
        m_Assembler.Divmod(k_B, true, true, Reg::Rcx);
        break;
    case BinOp::URem:
        m_Assembler.Divmod(k_B, false, true, Reg::Rcx);
        break;
    case BinOp::Shl:
        m_Assembler.ShiftCl(k_B, 4, Reg::Rax);
        break;
    case BinOp::LShr:
        m_Assembler.ShiftCl(k_B, 5, Reg::Rax);
        break;
    case BinOp::AShr:
        m_Assembler.ShiftCl(k_B, 7, Reg::Rax);
        break;
    case BinOp::And:
        m_Assembler.AndRr(k_B, Reg::Rax, Reg::Rcx);
        break;
    case BinOp::Or:
        m_Assembler.OrRr(k_B, Reg::Rax, Reg::Rcx);
        break;
    case BinOp::Xor:
        m_Assembler.XorRr(k_B, Reg::Rax, Reg::Rcx);
        break;
    case BinOp::FAdd:
    case BinOp::FSub:
    case BinOp::FMul:
    case BinOp::FDiv:
        FailUnsupported("unsupported binary op");
        return;
    }
    if (inst.m_Type->m_Kind == IrTypeNode::Kind::Int && inst.m_Type->m_Bits == 1)
    {
        m_Assembler.AndR64Imm32(Reg::Rax, 1);
    }
    StoreSlotGpr(inst.m_Result, inst.m_Type, Reg::Rax);
}

} // namespace Agni::X64
