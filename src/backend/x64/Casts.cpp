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

using Lowering::CastOp;
using Lowering::IrType;
using Lowering::IrTypeNode;

void FunctionEncoder::EmitCast(const FastInst& inst)
{
    const auto k_Cop = static_cast<CastOp>(inst.m_Op);
    const IrType k_From = inst.m_Type2;
    const IrType k_To = inst.m_Type;
    switch (k_Cop)
    {
    case CastOp::Zext:
        LoadScalarGpr(inst.m_A, k_From, Rax);
        if (k_From->m_Bits == 1)
        {
            m_Assembler.AndR64Imm32(Rax, 1);
        }
        else if (k_From->m_Bits == 8)
        {
            m_Assembler.MovzxR64R8(Rax, Rax);
        }
        else if (k_From->m_Bits == 16)
        {
            m_Assembler.MovzxR64R16(Rax, Rax);
        }
        else if (k_From->m_Bits == 32)
        {
            m_Assembler.MovR32R32(Rax, Rax);
        }
        if (IsI128(k_To))
        {
            m_Assembler.XorR32R32(Rdx, Rdx);
            StoreSlotI128(inst.m_Result, Rax, Rdx);
        }
        else
        {
            StoreSlotGpr(inst.m_Result, k_To, Rax);
        }
        break;
    case CastOp::Sext:
        LoadScalarGpr(inst.m_A, k_From, Rax);
        if (k_From->m_Bits == 1)
        {
            m_Assembler.AndR64Imm32(Rax, 1);
            m_Assembler.NegR64(Rax);
        }
        else if (k_From->m_Bits == 8)
        {
            m_Assembler.MovsxR64R8(Rax, Rax);
        }
        else if (k_From->m_Bits == 16)
        {
            m_Assembler.MovsxR64R16(Rax, Rax);
        }
        else if (k_From->m_Bits == 32)
        {
            m_Assembler.MovsxR64R32(Rax, Rax);
        }
        if (IsI128(k_To))
        {
            m_Assembler.MovR64R64(Rdx, Rax);
            m_Assembler.ShiftImm8(8, 7 /* SAR */, Rdx, 63);
            StoreSlotI128(inst.m_Result, Rax, Rdx);
        }
        else
        {
            StoreSlotGpr(inst.m_Result, k_To, Rax);
        }
        break;
    case CastOp::Trunc:
        if (IsI128(k_From))
        {
            LoadI128(inst.m_A, Rax, Rdx);
        }
        else
        {
            LoadScalarGpr(inst.m_A, k_From, Rax);
        }
        if (k_To->m_Bits == 1)
        {
            m_Assembler.AndR64Imm32(Rax, 1);
        }
        StoreSlotGpr(inst.m_Result, k_To, Rax);
        break;
    case CastOp::PtrToInt:
    case CastOp::PtrToAddr:
    case CastOp::IntToPtr:
        LoadScalarGpr(inst.m_A, k_From, Rax);
        StoreSlotGpr(inst.m_Result, k_To, Rax);
        break;
    case CastOp::Bitcast:
    {
        const uint64_t k_SzFrom = m_Environment.m_Types.AllocSize(k_From);
        const uint64_t k_SzTo = m_Environment.m_Types.AllocSize(k_To);
        if (k_SzFrom != k_SzTo)
        {
            FailUnsupported("bitcast size mismatch");
            return;
        }
        StoreValToMem(inst.m_A, k_From, Rbp, -m_Function.m_Vals[inst.m_Result].m_RbpOff);
        break;
    }
    case CastOp::FPExt:
        LoadFpXmm(inst.m_A, false, Xmm0, Rax);
        m_Assembler.Cvtss2sd(Xmm0, Xmm0);
        StoreSlotFp(inst.m_Result, true, Xmm0);
        break;
    case CastOp::FPTrunc:
        LoadFpXmm(inst.m_A, true, Xmm0, Rax);
        m_Assembler.Cvtsd2ss(Xmm0, Xmm0);
        StoreSlotFp(inst.m_Result, false, Xmm0);
        break;
    case CastOp::SIToFP:
    {
        const bool k_IsF64 = k_To->m_Kind == IrTypeNode::Kind::Double;
        if (IsI128(k_From))
        {
            const char* rtSym = k_IsF64 ? "__floattidf" : "__floattisf";
            if (m_Environment.m_IsWindows)
            {
                LoadI128(inst.m_A, Rax, Rdx);
                m_Assembler.StoreMem(8, Rbp, -m_I128TmpA, Rax);
                m_Assembler.StoreMem(8, Rbp, -m_I128TmpA + 8, Rdx);
                m_Assembler.LeaMem(Rcx, Rbp, -m_I128TmpA);
                m_Assembler.CallSym(rtSym);
            }
            else
            {
                LoadI128(inst.m_A, Rdi, Rsi);
                m_Assembler.CallSym(rtSym);
            }
            StoreSlotFp(inst.m_Result, k_IsF64, Xmm0);
            break;
        }
        LoadScalarGpr(inst.m_A, k_From, Rax);
        if (k_From->m_Bits == 1)
        {
            m_Assembler.AndR64Imm32(Rax, 1);
            m_Assembler.NegR64(Rax);
        }
        else if (k_From->m_Bits == 8)
        {
            m_Assembler.MovsxR64R8(Rax, Rax);
        }
        else if (k_From->m_Bits == 16)
        {
            m_Assembler.MovsxR64R16(Rax, Rax);
        }
        else if (k_From->m_Bits == 32)
        {
            m_Assembler.MovsxR64R32(Rax, Rax);
        }
        m_Assembler.CvtSi2fp(k_IsF64, true, Xmm0, Rax);
        StoreSlotFp(inst.m_Result, k_IsF64, Xmm0);
        break;
    }
    case CastOp::UIToFP:
    {
        const bool k_IsF64 = k_To->m_Kind == IrTypeNode::Kind::Double;
        if (IsI128(k_From))
        {
            const char* rtSym = k_IsF64 ? "__floatuntidf" : "__floatuntisf";
            if (m_Environment.m_IsWindows)
            {
                LoadI128(inst.m_A, Rax, Rdx);
                m_Assembler.StoreMem(8, Rbp, -m_I128TmpA, Rax);
                m_Assembler.StoreMem(8, Rbp, -m_I128TmpA + 8, Rdx);
                m_Assembler.LeaMem(Rcx, Rbp, -m_I128TmpA);
                m_Assembler.CallSym(rtSym);
            }
            else
            {
                LoadI128(inst.m_A, Rdi, Rsi);
                m_Assembler.CallSym(rtSym);
            }
            StoreSlotFp(inst.m_Result, k_IsF64, Xmm0);
            break;
        }
        LoadScalarGpr(inst.m_A, k_From, Rax);
        if (k_From->m_Bits < 64)
        {
            if (k_From->m_Bits == 1)
            {
                m_Assembler.AndR64Imm32(Rax, 1);
            }
            else if (k_From->m_Bits == 8)
            {
                m_Assembler.MovzxR64R8(Rax, Rax);
            }
            else if (k_From->m_Bits == 16)
            {
                m_Assembler.MovzxR64R16(Rax, Rax);
            }
            else if (k_From->m_Bits == 32)
            {
                m_Assembler.MovR32R32(Rax, Rax);
            }
            m_Assembler.CvtSi2fp(k_IsF64, true, Xmm0, Rax);
        }
        else
        {
            const uint32_t k_Big = m_Assembler.NewLabel();
            const uint32_t k_Done = m_Assembler.NewLabel();
            m_Assembler.TestRr(8, Rax, Rax);
            m_Assembler.Jcc(CcS, k_Big);
            m_Assembler.CvtSi2fp(k_IsF64, true, Xmm0, Rax);
            m_Assembler.Jmp(k_Done);
            m_Assembler.Bind(k_Big);
            // (x >> 1) | (x & 1), convert, double
            m_Assembler.MovR64R64(Rcx, Rax);
            m_Assembler.ShiftImm8(8, 5 /* SHR */, Rax, 1);
            m_Assembler.AndR64Imm32(Rcx, 1);
            m_Assembler.OrRr(8, Rax, Rcx);
            m_Assembler.CvtSi2fp(k_IsF64, true, Xmm0, Rax);
            m_Assembler.FpBinop(k_IsF64, 0x58U /* ADD */, Xmm0, Xmm0);
            m_Assembler.Bind(k_Done);
        }
        StoreSlotFp(inst.m_Result, k_IsF64, Xmm0);
        break;
    }
    case CastOp::FPToSI:
    {
        const bool k_IsF64 = k_From->m_Kind == IrTypeNode::Kind::Double;
        LoadFpXmm(inst.m_A, k_IsF64, Xmm0, Rax);
        if (IsI128(k_To))
        {
            const char* rtSym = k_IsF64 ? "__fixdfti" : "__fixsfti";
            m_Assembler.CallSym(rtSym);
            if (m_Environment.m_IsWindows)
            {
                m_Assembler.MovGprXmm(true, Rax, Xmm0);
                m_Assembler.Pshufd(Xmm0, Xmm0, 0xEEU);
                m_Assembler.MovGprXmm(true, Rdx, Xmm0);
            }
            StoreSlotI128(inst.m_Result, Rax, Rdx);
            break;
        }
        m_Assembler.CvttFp2si(k_IsF64, true, Rax, Xmm0);
        StoreSlotGpr(inst.m_Result, k_To, Rax);
        break;
    }
    case CastOp::FPToUI:
    {
        const bool k_IsF64 = k_From->m_Kind == IrTypeNode::Kind::Double;
        LoadFpXmm(inst.m_A, k_IsF64, Xmm0, Rax);
        if (IsI128(k_To))
        {
            const char* rtSym = k_IsF64 ? "__fixunsdfti" : "__fixunssfti";
            m_Assembler.CallSym(rtSym);
            if (m_Environment.m_IsWindows)
            {
                m_Assembler.MovGprXmm(true, Rax, Xmm0);
                m_Assembler.Pshufd(Xmm0, Xmm0, 0xEEU);
                m_Assembler.MovGprXmm(true, Rdx, Xmm0);
            }
            StoreSlotI128(inst.m_Result, Rax, Rdx);
            break;
        }
        if (k_To->m_Bits < 64)
        {
            m_Assembler.CvttFp2si(k_IsF64, true, Rax, Xmm0);
        }
        else
        {
            // Compare against 2^63: 0x43E0000000000000 (f64) or 0x5F000000 (f32)
            m_Assembler.MovImm64(Rcx, k_IsF64 ? 0x43E0000000000000ULL : 0x5F000000ULL);
            m_Assembler.MovXmmGpr(k_IsF64, Xmm1, Rcx);
            const uint32_t k_Big = m_Assembler.NewLabel();
            const uint32_t k_Done = m_Assembler.NewLabel();
            m_Assembler.Ucomi(k_IsF64, Xmm0, Xmm1);
            m_Assembler.Jcc(CcAe, k_Big);
            m_Assembler.CvttFp2si(k_IsF64, true, Rax, Xmm0);
            m_Assembler.Jmp(k_Done);
            m_Assembler.Bind(k_Big);
            m_Assembler.FpBinop(k_IsF64, 0x5CU /* SUB */, Xmm0, Xmm1);
            m_Assembler.CvttFp2si(k_IsF64, true, Rax, Xmm0);
            m_Assembler.MovImm64(Rcx, 0x8000000000000000ULL);
            m_Assembler.XorRr(8, Rax, Rcx);
            m_Assembler.Bind(k_Done);
        }
        StoreSlotGpr(inst.m_Result, k_To, Rax);
        break;
    }
    }
}

} // namespace Agni::X64
