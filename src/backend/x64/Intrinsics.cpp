#include "backend/x64/Intrinsics.hpp"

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

// Helper to emit an intrinsic call
void FunctionEncoder::EmitIntrinsic(const FastInst& inst)
{
    const std::string k_Sym = Lowering::SymbolOf(inst.m_Callee);
    if (k_Sym == "llvm.memcpy.p0.p0.i64")
    {
        LoadScalarGpr(inst.m_Args[0], m_Environment.m_Types.Ptr(), Reg::Rdi);
        LoadScalarGpr(inst.m_Args[1], m_Environment.m_Types.Ptr(), Reg::Rsi);
        LoadScalarGpr(inst.m_Args[2], m_Environment.m_Types.I64(), Reg::Rcx);
        m_Assembler.Cld();
        m_Assembler.RepMovsb();
        return;
    }
    if (k_Sym == "llvm.memset.p0.i64")
    {
        LoadScalarGpr(inst.m_Args[0], m_Environment.m_Types.Ptr(), Reg::Rdi);
        LoadScalarGpr(inst.m_Args[1], m_Environment.m_Types.I8(), Reg::Rax);
        LoadScalarGpr(inst.m_Args[2], m_Environment.m_Types.I64(), Reg::Rcx);
        m_Assembler.Cld();
        m_Assembler.RepStosb();
        return;
    }
    if (k_Sym == "llvm.memmove.p0.p0.i64")
    {
        LoadScalarGpr(inst.m_Args[0], m_Environment.m_Types.Ptr(), Reg::Rdi);
        LoadScalarGpr(inst.m_Args[1], m_Environment.m_Types.Ptr(), Reg::Rsi);
        LoadScalarGpr(inst.m_Args[2], m_Environment.m_Types.I64(), Reg::Rcx);
        const uint32_t k_Fwd = m_Assembler.NewLabel();
        const uint32_t k_Done = m_Assembler.NewLabel();
        m_Assembler.TestRr(8, Reg::Rcx, Reg::Rcx);
        m_Assembler.Jcc(Cc::CcE, k_Done);
        m_Assembler.CmpRr(8, Reg::Rdi, Reg::Rsi);
        m_Assembler.Jcc(Cc::CcBe, k_Fwd);
        // backward copy: rdi += rcx - 1; rsi += rcx - 1; std; rep movsb; cld
        m_Assembler.AddRr(8, Reg::Rdi, Reg::Rcx);
        m_Assembler.SubR64Imm32(Reg::Rdi, 1);
        m_Assembler.AddRr(8, Reg::Rsi, Reg::Rcx);
        m_Assembler.SubR64Imm32(Reg::Rsi, 1);
        m_Assembler.Std();
        m_Assembler.RepMovsb();
        m_Assembler.Cld();
        m_Assembler.Jmp(k_Done);
        m_Assembler.Bind(k_Fwd);
        m_Assembler.Cld();
        m_Assembler.RepMovsb();
        m_Assembler.Bind(k_Done);
        return;
    }
    if (k_Sym == "llvm.x86.sse2.pause")
    {
        m_Assembler.Pause();
        return;
    }
    if (IsSupportedOverflowIntrinsic(k_Sym))
    {
        const IrType k_ElemTy = inst.m_Callee.m_Params[0];
        const int32_t k_DstOff = m_Function.m_Vals[inst.m_Result].m_RbpOff;
        const auto k_OvOffRes = PhysicalFieldOffset(m_Environment.m_Types, inst.m_Type, 1);
        if (!k_OvOffRes)
        {
            FailUnsupported(k_OvOffRes.error());
            return;
        }
        const uint64_t k_OvOff = *k_OvOffRes;
        if (IsI128(k_ElemTy))
        {
            if (k_Sym.starts_with("llvm.sadd.") || k_Sym.starts_with("llvm.uadd."))
            {
                const bool k_IsSigned = k_Sym.starts_with("llvm.sadd.");
                LoadI128(inst.m_Args[0], Reg::Rax, Reg::Rdx);
                LoadI128(inst.m_Args[1], Reg::Rcx, Reg::R8);
                m_Assembler.AddRr(8, Reg::Rax, Reg::Rcx);
                m_Assembler.AdcR64R64(Reg::Rdx, Reg::R8);
                m_Assembler.Setcc(k_IsSigned ? Cc::CcO : Cc::CcB, Reg::R9);
                m_Assembler.StoreMem(8, Reg::Rbp, -k_DstOff, Reg::Rax);
                m_Assembler.StoreMem(8, Reg::Rbp, -k_DstOff + 8, Reg::Rdx);
                m_Assembler.StoreMem(1, Reg::Rbp, -k_DstOff + static_cast<int32_t>(k_OvOff), Reg::R9);
                return;
            }
            if (k_Sym.starts_with("llvm.ssub.") || k_Sym.starts_with("llvm.usub."))
            {
                const bool k_IsSigned = k_Sym.starts_with("llvm.ssub.");
                LoadI128(inst.m_Args[0], Reg::Rax, Reg::Rdx);
                LoadI128(inst.m_Args[1], Reg::Rcx, Reg::R8);
                m_Assembler.SubRr(8, Reg::Rax, Reg::Rcx);
                m_Assembler.SbbR64R64(Reg::Rdx, Reg::R8);
                m_Assembler.Setcc(k_IsSigned ? Cc::CcO : Cc::CcB, Reg::R9);
                m_Assembler.StoreMem(8, Reg::Rbp, -k_DstOff, Reg::Rax);
                m_Assembler.StoreMem(8, Reg::Rbp, -k_DstOff + 8, Reg::Rdx);
                m_Assembler.StoreMem(1, Reg::Rbp, -k_DstOff + static_cast<int32_t>(k_OvOff), Reg::R9);
                return;
            }
            if (k_Sym.starts_with("llvm.umul.") || k_Sym.starts_with("llvm.smul."))
            {
                const bool k_IsSigned = k_Sym.starts_with("llvm.smul.");
                LoadI128(inst.m_Args[0], Reg::R8, Reg::R9);   // a_lo, a_hi
                LoadI128(inst.m_Args[1], Reg::R10, Reg::R11); // b_lo, b_hi
                if (k_IsSigned)
                {
                    // Save neg_res = (a_hi ^ b_hi) < 0 in dst ov byte temporarily.
                    m_Assembler.MovR64R64(Reg::Rax, Reg::R9);
                    m_Assembler.XorRr(8, Reg::Rax, Reg::R11);
                    m_Assembler.TestRr(8, Reg::Rax, Reg::Rax);
                    m_Assembler.Setcc(Cc::CcS, Reg::Rax);
                    m_Assembler.StoreMem(1, Reg::Rbp, -k_DstOff + static_cast<int32_t>(k_OvOff), Reg::Rax);
                    // |a|
                    const uint32_t k_APos = m_Assembler.NewLabel();
                    m_Assembler.TestRr(8, Reg::R9, Reg::R9);
                    m_Assembler.Jcc(Cc::CcNs, k_APos);
                    m_Assembler.XorR32R32(Reg::Rax, Reg::Rax);
                    m_Assembler.NotR(8, Reg::R8);
                    m_Assembler.NotR(8, Reg::R9);
                    m_Assembler.AddR64Imm32(Reg::R8, 1);
                    m_Assembler.AdcR64R64(Reg::R9, Reg::Rax);
                    m_Assembler.Bind(k_APos);
                    // |b|
                    const uint32_t k_BPos = m_Assembler.NewLabel();
                    m_Assembler.TestRr(8, Reg::R11, Reg::R11);
                    m_Assembler.Jcc(Cc::CcNs, k_BPos);
                    m_Assembler.XorR32R32(Reg::Rax, Reg::Rax);
                    m_Assembler.NotR(8, Reg::R10);
                    m_Assembler.NotR(8, Reg::R11);
                    m_Assembler.AddR64Imm32(Reg::R10, 1);
                    m_Assembler.AdcR64R64(Reg::R11, Reg::Rax);
                    m_Assembler.Bind(k_BPos);
                }
                // Unsigned 128x128 -> (RAX = u_lo, RDX = u_hi), RDI = uov
                m_Assembler.TestRr(8, Reg::R9, Reg::R9);
                m_Assembler.Setcc(Cc::CcNe, Reg::Rdi);
                m_Assembler.TestRr(8, Reg::R11, Reg::R11);
                m_Assembler.Setcc(Cc::CcNe, Reg::Rsi);
                m_Assembler.AndRr(1, Reg::Rdi, Reg::Rsi);
                // a_hi * b_lo
                m_Assembler.MovR64R64(Reg::Rax, Reg::R9);
                m_Assembler.MulR(8, Reg::R10);
                m_Assembler.Setcc(Cc::CcB, Reg::Rsi);
                m_Assembler.OrRr(1, Reg::Rdi, Reg::Rsi);
                m_Assembler.MovR64R64(Reg::Rcx, Reg::Rax);
                // a_lo * b_hi
                m_Assembler.MovR64R64(Reg::Rax, Reg::R8);
                m_Assembler.MulR(8, Reg::R11);
                m_Assembler.Setcc(Cc::CcB, Reg::Rsi);
                m_Assembler.OrRr(1, Reg::Rdi, Reg::Rsi);
                m_Assembler.AddRr(8, Reg::Rcx, Reg::Rax);
                m_Assembler.Setcc(Cc::CcB, Reg::Rsi);
                m_Assembler.OrRr(1, Reg::Rdi, Reg::Rsi);
                // a_lo * b_lo
                m_Assembler.MovR64R64(Reg::Rax, Reg::R8);
                m_Assembler.MulR(8, Reg::R10);
                m_Assembler.AddRr(8, Reg::Rdx, Reg::Rcx);
                m_Assembler.Setcc(Cc::CcB, Reg::Rsi);
                m_Assembler.OrRr(1, Reg::Rdi, Reg::Rsi);

                if (k_IsSigned)
                {
                    const uint32_t k_IsNeg = m_Assembler.NewLabel();
                    const uint32_t k_DoneMul = m_Assembler.NewLabel();
                    m_Assembler.LoadMem(1, Reg::Rcx, Reg::Rbp, -k_DstOff + static_cast<int32_t>(k_OvOff));
                    m_Assembler.TestR8Imm8(Reg::Rcx, 1);
                    m_Assembler.Jcc(Cc::CcNe, k_IsNeg);
                    // Non-negative product: overflow if uov || (u_hi < 0)
                    m_Assembler.TestRr(8, Reg::Rdx, Reg::Rdx);
                    m_Assembler.Setcc(Cc::CcS, Reg::Rsi);
                    m_Assembler.OrRr(1, Reg::Rdi, Reg::Rsi);
                    m_Assembler.Jmp(k_DoneMul);
                    m_Assembler.Bind(k_IsNeg);
                    // Negate (RAX, RDX); overflow if uov || (neg != 0 && neg_hi >= 0)
                    m_Assembler.XorR32R32(Reg::Rcx, Reg::Rcx);
                    m_Assembler.NotR(8, Reg::Rax);
                    m_Assembler.NotR(8, Reg::Rdx);
                    m_Assembler.AddR64Imm32(Reg::Rax, 1);
                    m_Assembler.AdcR64R64(Reg::Rdx, Reg::Rcx);
                    m_Assembler.MovR64R64(Reg::R8, Reg::Rax);
                    m_Assembler.OrRr(8, Reg::R8, Reg::Rdx);
                    m_Assembler.Setcc(Cc::CcNe, Reg::Rsi);
                    m_Assembler.TestRr(8, Reg::Rdx, Reg::Rdx);
                    m_Assembler.Setcc(Cc::CcNs, Reg::Rcx);
                    m_Assembler.AndRr(1, Reg::Rcx, Reg::Rsi);
                    m_Assembler.OrRr(1, Reg::Rdi, Reg::Rcx);
                    m_Assembler.Bind(k_DoneMul);
                }
                m_Assembler.StoreMem(8, Reg::Rbp, -k_DstOff, Reg::Rax);
                m_Assembler.StoreMem(8, Reg::Rbp, -k_DstOff + 8, Reg::Rdx);
                m_Assembler.StoreMem(1, Reg::Rbp, -k_DstOff + static_cast<int32_t>(k_OvOff), Reg::Rdi);
                return;
            }
        }
        const unsigned k_B = ValBytes(k_ElemTy);
        LoadScalarGpr(inst.m_Args[0], k_ElemTy, Reg::Rax);
        LoadScalarGpr(inst.m_Args[1], k_ElemTy, Reg::Rcx);
        if (k_Sym.starts_with("llvm.sadd."))
        {
            m_Assembler.AddRr(k_B, Reg::Rax, Reg::Rcx);
            m_Assembler.Setcc(Cc::CcO, Reg::Rdx);
        }
        else if (k_Sym.starts_with("llvm.uadd."))
        {
            m_Assembler.AddRr(k_B, Reg::Rax, Reg::Rcx);
            m_Assembler.Setcc(Cc::CcB, Reg::Rdx);
        }
        else if (k_Sym.starts_with("llvm.ssub."))
        {
            m_Assembler.SubRr(k_B, Reg::Rax, Reg::Rcx);
            m_Assembler.Setcc(Cc::CcO, Reg::Rdx);
        }
        else if (k_Sym.starts_with("llvm.usub."))
        {
            m_Assembler.SubRr(k_B, Reg::Rax, Reg::Rcx);
            m_Assembler.Setcc(Cc::CcB, Reg::Rdx);
        }
        else if (k_Sym.starts_with("llvm.smul."))
        {
            m_Assembler.ImulRr(k_B, Reg::Rax, Reg::Rcx);
            m_Assembler.Setcc(Cc::CcO, Reg::Rdx);
        }
        else if (k_Sym.starts_with("llvm.umul."))
        {
            m_Assembler.MulR(k_B, Reg::Rcx);
            m_Assembler.Setcc(Cc::CcB, Reg::Rdx);
        }
        m_Assembler.StoreMem(k_B, Reg::Rbp, -k_DstOff, Reg::Rax);
        m_Assembler.StoreMem(1, Reg::Rbp, -k_DstOff + static_cast<int32_t>(k_OvOff), Reg::Rdx);
        return;
    }
    if (k_Sym == "llvm.fabs.f32")
    {
        LoadScalarGpr(inst.m_Args[0], m_Environment.m_Types.F32(), Reg::Rax);
        m_Assembler.MovImm64(Reg::Rcx, 0x7FFFFFFFULL);
        m_Assembler.AndRr(4, Reg::Rax, Reg::Rcx);
        StoreSlotGpr(inst.m_Result, m_Environment.m_Types.F32(), Reg::Rax);
        return;
    }
    if (k_Sym == "llvm.fabs.f64")
    {
        LoadScalarGpr(inst.m_Args[0], m_Environment.m_Types.F64(), Reg::Rax);
        m_Assembler.MovImm64(Reg::Rcx, 0x7FFFFFFFFFFFFFFFULL);
        m_Assembler.AndRr(8, Reg::Rax, Reg::Rcx);
        StoreSlotGpr(inst.m_Result, m_Environment.m_Types.F64(), Reg::Rax);
        return;
    }
    if (k_Sym == "llvm.sqrt.f32" || k_Sym == "llvm.sqrt.f64")
    {
        const bool k_IsF64 = k_Sym == "llvm.sqrt.f64";
        LoadFpXmm(inst.m_Args[0], k_IsF64, Xmm::Xmm0, Reg::Rax);
        m_Assembler.FpBinop(k_IsF64, 0x51U, Xmm::Xmm0, Xmm::Xmm0);
        StoreSlotFp(inst.m_Result, k_IsF64, Xmm::Xmm0);
        return;
    }
    if (k_Sym == "llvm.copysign.f32" || k_Sym == "llvm.copysign.f64")
    {
        const bool k_IsF64 = k_Sym == "llvm.copysign.f64";
        const unsigned k_B = k_IsF64 ? 8U : 4U;
        LoadScalarGpr(inst.m_Args[0], inst.m_Type, Reg::Rax);
        LoadScalarGpr(inst.m_Args[1], inst.m_Type, Reg::Rcx);
        m_Assembler.MovImm64(Reg::Rdx, k_IsF64 ? 0x7FFFFFFFFFFFFFFFULL : 0x7FFFFFFFULL);
        m_Assembler.AndRr(k_B, Reg::Rax, Reg::Rdx);
        m_Assembler.MovImm64(Reg::Rdx, k_IsF64 ? 0x8000000000000000ULL : 0x80000000ULL);
        m_Assembler.AndRr(k_B, Reg::Rcx, Reg::Rdx);
        m_Assembler.OrRr(k_B, Reg::Rax, Reg::Rcx);
        StoreSlotGpr(inst.m_Result, inst.m_Type, Reg::Rax);
        return;
    }
    if (k_Sym.starts_with("llvm.bswap.i"))
    {
        if (IsI128(inst.m_Type))
        {
            LoadI128(inst.m_Args[0], Reg::Rax, Reg::Rdx);
            m_Assembler.BswapR(8, Reg::Rax);
            m_Assembler.BswapR(8, Reg::Rdx);
            StoreSlotI128(inst.m_Result, Reg::Rdx, Reg::Rax);
            return;
        }
        const unsigned k_B = ValBytes(inst.m_Type);
        LoadScalarGpr(inst.m_Args[0], inst.m_Type, Reg::Rax);
        m_Assembler.BswapR(k_B, Reg::Rax);
        StoreSlotGpr(inst.m_Result, inst.m_Type, Reg::Rax);
        return;
    }
    if (k_Sym.starts_with("llvm.ctlz.i"))
    {
        if (IsI128(inst.m_Type))
        {
            LoadI128(inst.m_Args[0], Reg::R8, Reg::R9);
            const uint32_t k_HiNz = m_Assembler.NewLabel();
            const uint32_t k_LoNz = m_Assembler.NewLabel();
            const uint32_t k_Done = m_Assembler.NewLabel();
            m_Assembler.TestRr(8, Reg::R9, Reg::R9);
            m_Assembler.Jcc(Cc::CcNe, k_HiNz);
            m_Assembler.TestRr(8, Reg::R8, Reg::R8);
            m_Assembler.Jcc(Cc::CcNe, k_LoNz);
            m_Assembler.MovImm64(Reg::Rax, 128);
            m_Assembler.Jmp(k_Done);
            m_Assembler.Bind(k_HiNz);
            m_Assembler.BsrR64R64(Reg::Rcx, Reg::R9);
            m_Assembler.MovImm64(Reg::Rax, 63);
            m_Assembler.SubRr(8, Reg::Rax, Reg::Rcx);
            m_Assembler.Jmp(k_Done);
            m_Assembler.Bind(k_LoNz);
            m_Assembler.BsrR64R64(Reg::Rcx, Reg::R8);
            m_Assembler.MovImm64(Reg::Rax, 127);
            m_Assembler.SubRr(8, Reg::Rax, Reg::Rcx);
            m_Assembler.Bind(k_Done);
            m_Assembler.XorR32R32(Reg::Rdx, Reg::Rdx);
            StoreSlotI128(inst.m_Result, Reg::Rax, Reg::Rdx);
            return;
        }
        const unsigned k_Bits = inst.m_Type->m_Bits;
        LoadScalarGpr(inst.m_Args[0], inst.m_Type, Reg::Rax);
        if (k_Bits < 64)
        {
            if (k_Bits == 8)
            {
                m_Assembler.MovzxR64R8(Reg::Rax, Reg::Rax);
            }
            else if (k_Bits == 16)
            {
                m_Assembler.MovzxR64R16(Reg::Rax, Reg::Rax);
            }
            else
            {
                m_Assembler.MovR32R32(Reg::Rax, Reg::Rax);
            }
        }
        const uint32_t k_Nonz = m_Assembler.NewLabel();
        const uint32_t k_Done = m_Assembler.NewLabel();
        m_Assembler.TestRr(8, Reg::Rax, Reg::Rax);
        m_Assembler.Jcc(Cc::CcNe, k_Nonz);
        m_Assembler.MovImm64(Reg::Rax, k_Bits);
        m_Assembler.Jmp(k_Done);
        m_Assembler.Bind(k_Nonz);
        m_Assembler.BsrR64R64(Reg::Rcx, Reg::Rax);
        m_Assembler.MovImm64(Reg::Rax, k_Bits - 1);
        m_Assembler.SubRr(8, Reg::Rax, Reg::Rcx);
        m_Assembler.Bind(k_Done);
        StoreSlotGpr(inst.m_Result, inst.m_Type, Reg::Rax);
        return;
    }
    if (k_Sym.starts_with("llvm.cttz.i"))
    {
        if (IsI128(inst.m_Type))
        {
            LoadI128(inst.m_Args[0], Reg::R8, Reg::R9);
            const uint32_t k_LoNz = m_Assembler.NewLabel();
            const uint32_t k_HiNz = m_Assembler.NewLabel();
            const uint32_t k_Done = m_Assembler.NewLabel();
            m_Assembler.TestRr(8, Reg::R8, Reg::R8);
            m_Assembler.Jcc(Cc::CcNe, k_LoNz);
            m_Assembler.TestRr(8, Reg::R9, Reg::R9);
            m_Assembler.Jcc(Cc::CcNe, k_HiNz);
            m_Assembler.MovImm64(Reg::Rax, 128);
            m_Assembler.Jmp(k_Done);
            m_Assembler.Bind(k_LoNz);
            m_Assembler.BsfR64R64(Reg::Rax, Reg::R8);
            m_Assembler.Jmp(k_Done);
            m_Assembler.Bind(k_HiNz);
            m_Assembler.BsfR64R64(Reg::Rax, Reg::R9);
            m_Assembler.AddR64Imm32(Reg::Rax, 64);
            m_Assembler.Bind(k_Done);
            m_Assembler.XorR32R32(Reg::Rdx, Reg::Rdx);
            StoreSlotI128(inst.m_Result, Reg::Rax, Reg::Rdx);
            return;
        }
        const unsigned k_Bits = inst.m_Type->m_Bits;
        LoadScalarGpr(inst.m_Args[0], inst.m_Type, Reg::Rax);
        if (k_Bits < 64)
        {
            if (k_Bits == 8)
            {
                m_Assembler.MovzxR64R8(Reg::Rax, Reg::Rax);
            }
            else if (k_Bits == 16)
            {
                m_Assembler.MovzxR64R16(Reg::Rax, Reg::Rax);
            }
            else
            {
                m_Assembler.MovR32R32(Reg::Rax, Reg::Rax);
            }
        }
        const uint32_t k_Nonz = m_Assembler.NewLabel();
        const uint32_t k_Done = m_Assembler.NewLabel();
        m_Assembler.TestRr(8, Reg::Rax, Reg::Rax);
        m_Assembler.Jcc(Cc::CcNe, k_Nonz);
        m_Assembler.MovImm64(Reg::Rax, k_Bits);
        m_Assembler.Jmp(k_Done);
        m_Assembler.Bind(k_Nonz);
        m_Assembler.BsfR64R64(Reg::Rax, Reg::Rax);
        m_Assembler.Bind(k_Done);
        StoreSlotGpr(inst.m_Result, inst.m_Type, Reg::Rax);
        return;
    }
    if (k_Sym.starts_with("llvm.ctpop.i"))
    {
        if (IsI128(inst.m_Type))
        {
            LoadI128(inst.m_Args[0], Reg::Rax, Reg::R8);
            m_Assembler.XorR32R32(Reg::Rcx, Reg::Rcx);
            const auto k_PopLoop = [&](Reg r)
            {
                const uint32_t k_Lp = m_Assembler.NewLabel();
                const uint32_t k_Dn = m_Assembler.NewLabel();
                m_Assembler.Bind(k_Lp);
                m_Assembler.TestRr(8, r, r);
                m_Assembler.Jcc(Cc::CcE, k_Dn);
                m_Assembler.MovR64R64(Reg::Rdx, r);
                m_Assembler.SubR64Imm32(Reg::Rdx, 1);
                m_Assembler.AndRr(8, r, Reg::Rdx);
                m_Assembler.AddR64Imm32(Reg::Rcx, 1);
                m_Assembler.Jmp(k_Lp);
                m_Assembler.Bind(k_Dn);
            };
            k_PopLoop(Reg::Rax);
            k_PopLoop(Reg::R8);
            m_Assembler.XorR32R32(Reg::Rdx, Reg::Rdx);
            StoreSlotI128(inst.m_Result, Reg::Rcx, Reg::Rdx);
            return;
        }
        const unsigned k_Bits = inst.m_Type->m_Bits;
        LoadScalarGpr(inst.m_Args[0], inst.m_Type, Reg::Rax);
        if (k_Bits == 8)
        {
            m_Assembler.MovzxR64R8(Reg::Rax, Reg::Rax);
        }
        else if (k_Bits == 16)
        {
            m_Assembler.MovzxR64R16(Reg::Rax, Reg::Rax);
        }
        else if (k_Bits == 32)
        {
            m_Assembler.MovR32R32(Reg::Rax, Reg::Rax);
        }
        // Portable Kernighan bit-count loop (works on all x86_64 CPUs, zero ISA
        // req).
        m_Assembler.XorR32R32(Reg::Rcx, Reg::Rcx);
        const uint32_t k_Lp = m_Assembler.NewLabel();
        const uint32_t k_Dn = m_Assembler.NewLabel();
        m_Assembler.Bind(k_Lp);
        m_Assembler.TestRr(8, Reg::Rax, Reg::Rax);
        m_Assembler.Jcc(Cc::CcE, k_Dn);
        m_Assembler.MovR64R64(Reg::Rdx, Reg::Rax);
        m_Assembler.SubR64Imm32(Reg::Rdx, 1);
        m_Assembler.AndRr(8, Reg::Rax, Reg::Rdx);
        m_Assembler.AddR64Imm32(Reg::Rcx, 1);
        m_Assembler.Jmp(k_Lp);
        m_Assembler.Bind(k_Dn);
        StoreSlotGpr(inst.m_Result, inst.m_Type, Reg::Rcx);
        return;
    }
    if (k_Sym.starts_with("llvm.fshl.i") || k_Sym.starts_with("llvm.fshr.i"))
    {
        const bool k_IsLeft = k_Sym.starts_with("llvm.fshl.");
        if (IsI128(inst.m_Type))
        {
            // fshl(hi, lo, s): (hi << (s%128)) | (lo >> (128 - s%128))
            // fshr(hi, lo, s): (lo >> (s%128)) | (hi << (128 - s%128))
            LoadI128(inst.m_Args[2], Reg::Rcx, Reg::Rax); // shift in CL
            m_Assembler.AndR64Imm32(Reg::Rcx, 127);
            const uint32_t k_Nonz = m_Assembler.NewLabel();
            const uint32_t k_Done = m_Assembler.NewLabel();
            m_Assembler.TestRr(4, Reg::Rcx, Reg::Rcx);
            m_Assembler.Jcc(Cc::CcNe, k_Nonz);
            LoadI128(k_IsLeft ? inst.m_Args[0] : inst.m_Args[1], Reg::Rax, Reg::Rdx);
            m_Assembler.Jmp(k_Done);
            m_Assembler.Bind(k_Nonz);
            // Save shift s in R11
            m_Assembler.MovR64R64(Reg::R11, Reg::Rcx);
            const auto k_Shl128 = [&](Reg lo, Reg hi, Reg cntInRcx)
            {
                (void)cntInRcx;
                const uint32_t k_Ge64 = m_Assembler.NewLabel();
                const uint32_t k_Sd = m_Assembler.NewLabel();
                m_Assembler.TestR8Imm8(Reg::Rcx, 64);
                m_Assembler.Jcc(Cc::CcNe, k_Ge64);
                m_Assembler.ShldR64R64Cl(hi, lo);
                m_Assembler.ShiftCl(8, 4 /* SHL */, lo);
                m_Assembler.Jmp(k_Sd);
                m_Assembler.Bind(k_Ge64);
                m_Assembler.MovR64R64(hi, lo);
                m_Assembler.ShiftCl(8, 4 /* SHL */, hi);
                m_Assembler.XorR32R32(lo, lo);
                m_Assembler.Bind(k_Sd);
            };
            const auto k_Lshr128 = [&](Reg lo, Reg hi, Reg cntInRcx)
            {
                (void)cntInRcx;
                const uint32_t k_Ge64 = m_Assembler.NewLabel();
                const uint32_t k_Sd = m_Assembler.NewLabel();
                m_Assembler.TestR8Imm8(Reg::Rcx, 64);
                m_Assembler.Jcc(Cc::CcNe, k_Ge64);
                m_Assembler.ShrdR64R64Cl(lo, hi);
                m_Assembler.ShiftCl(8, 5 /* SHR */, hi);
                m_Assembler.Jmp(k_Sd);
                m_Assembler.Bind(k_Ge64);
                m_Assembler.MovR64R64(lo, hi);
                m_Assembler.ShiftCl(8, 5 /* SHR */, lo);
                m_Assembler.XorR32R32(hi, hi);
                m_Assembler.Bind(k_Sd);
            };
            if (k_IsLeft)
            {
                LoadI128(inst.m_Args[0], Reg::R8, Reg::R9);
                k_Shl128(Reg::R8, Reg::R9, Reg::Rcx);
                m_Assembler.MovImm64(Reg::Rcx, 128);
                m_Assembler.SubRr(4, Reg::Rcx, Reg::R11);
                LoadI128(inst.m_Args[1], Reg::Rax, Reg::Rdx);
                k_Lshr128(Reg::Rax, Reg::Rdx, Reg::Rcx);
                m_Assembler.OrRr(8, Reg::Rax, Reg::R8);
                m_Assembler.OrRr(8, Reg::Rdx, Reg::R9);
            }
            else
            {
                LoadI128(inst.m_Args[1], Reg::R8, Reg::R9);
                k_Lshr128(Reg::R8, Reg::R9, Reg::Rcx);
                m_Assembler.MovImm64(Reg::Rcx, 128);
                m_Assembler.SubRr(4, Reg::Rcx, Reg::R11);
                LoadI128(inst.m_Args[0], Reg::Rax, Reg::Rdx);
                k_Shl128(Reg::Rax, Reg::Rdx, Reg::Rcx);
                m_Assembler.OrRr(8, Reg::Rax, Reg::R8);
                m_Assembler.OrRr(8, Reg::Rdx, Reg::R9);
            }
            m_Assembler.Bind(k_Done);
            StoreSlotI128(inst.m_Result, Reg::Rax, Reg::Rdx);
            return;
        }
        const unsigned k_Bits = inst.m_Type->m_Bits;
        const unsigned k_B = ValBytes(inst.m_Type);
        // fshl(hi, lo, s): ((hi << (s % W)) | (lo >> (W - s % W))) when s%W != 0
        // else hi fshr(hi, lo, s): ((lo >> (s % W)) | (hi << (W - s % W))) when s%W
        // != 0 else lo
        LoadScalarGpr(inst.m_Args[0], inst.m_Type, Reg::R8);  // hi
        LoadScalarGpr(inst.m_Args[1], inst.m_Type, Reg::R9);  // lo
        LoadScalarGpr(inst.m_Args[2], inst.m_Type, Reg::Rcx); // shift
        m_Assembler.AndR64Imm32(Reg::Rcx, static_cast<int32_t>(k_Bits - 1));
        const uint32_t k_Nonz = m_Assembler.NewLabel();
        const uint32_t k_Done = m_Assembler.NewLabel();
        m_Assembler.TestRr(4, Reg::Rcx, Reg::Rcx);
        m_Assembler.Jcc(Cc::CcNe, k_Nonz);
        m_Assembler.MovR64R64(Reg::Rax, k_IsLeft ? Reg::R8 : Reg::R9);
        m_Assembler.Jmp(k_Done);
        m_Assembler.Bind(k_Nonz);
        if (k_IsLeft)
        {
            m_Assembler.MovR64R64(Reg::Rax, Reg::R8);
            m_Assembler.ShiftCl(k_B, 4 /* SHL */, Reg::Rax);
            m_Assembler.MovImm64(Reg::Rdx, k_Bits);
            m_Assembler.SubRr(4, Reg::Rdx, Reg::Rcx);
            m_Assembler.MovR64R64(Reg::Rcx, Reg::Rdx);
            m_Assembler.MovR64R64(Reg::Rdx, Reg::R9);
            m_Assembler.ShiftCl(k_B, 5 /* SHR */, Reg::Rdx);
            m_Assembler.OrRr(k_B, Reg::Rax, Reg::Rdx);
        }
        else
        {
            m_Assembler.MovR64R64(Reg::Rax, Reg::R9);
            m_Assembler.ShiftCl(k_B, 5 /* SHR */, Reg::Rax);
            m_Assembler.MovImm64(Reg::Rdx, k_Bits);
            m_Assembler.SubRr(4, Reg::Rdx, Reg::Rcx);
            m_Assembler.MovR64R64(Reg::Rcx, Reg::Rdx);
            m_Assembler.MovR64R64(Reg::Rdx, Reg::R8);
            m_Assembler.ShiftCl(k_B, 4 /* SHL */, Reg::Rdx);
            m_Assembler.OrRr(k_B, Reg::Rax, Reg::Rdx);
        }
        m_Assembler.Bind(k_Done);
        StoreSlotGpr(inst.m_Result, inst.m_Type, Reg::Rax);
        return;
    }
    if (k_Sym.starts_with("llvm.abs.i"))
    {
        if (IsI128(inst.m_Type))
        {
            LoadI128(inst.m_Args[0], Reg::Rax, Reg::Rdx);
            m_Assembler.TestRr(8, Reg::Rdx, Reg::Rdx);
            const uint32_t k_Done = m_Assembler.NewLabel();
            m_Assembler.Jcc(Cc::CcNs, k_Done);
            m_Assembler.XorR32R32(Reg::Rcx, Reg::Rcx);
            m_Assembler.NegR(8, Reg::Rax);
            m_Assembler.AdcR64R64(Reg::Rdx, Reg::Rcx);
            m_Assembler.NegR(8, Reg::Rdx);
            m_Assembler.Bind(k_Done);
            StoreSlotI128(inst.m_Result, Reg::Rax, Reg::Rdx);
        }
        else
        {
            const unsigned k_B = ValBytes(inst.m_Type);
            LoadScalarGpr(inst.m_Args[0], inst.m_Type, Reg::Rax);
            m_Assembler.TestRr(k_B, Reg::Rax, Reg::Rax);
            const uint32_t k_Done = m_Assembler.NewLabel();
            m_Assembler.Jcc(Cc::CcNs, k_Done);
            m_Assembler.NegR(k_B, Reg::Rax);
            m_Assembler.Bind(k_Done);
            StoreSlotGpr(inst.m_Result, inst.m_Type, Reg::Rax);
        }
        return;
    }
    FailUnsupported("unhandled intrinsic in emit: " + k_Sym);
}

} // namespace Agni::X64
