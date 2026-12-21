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

auto FunctionEncoder::ValBytes(IrType t) -> unsigned
{
    if (t->m_Kind == IrTypeNode::Kind::Ptr)
    {
        return 8;
    }
    if (t->m_Kind == IrTypeNode::Kind::Float)
    {
        return 4;
    }
    if (t->m_Kind == IrTypeNode::Kind::Double)
    {
        return 8;
    }
    if (t->m_Kind == IrTypeNode::Kind::Int)
    {
        if (t->m_Bits == 128)
        {
            FailUnsupported("val_bytes called on i128");
            return 0;
        }
        return t->m_Bits <= 8 ? 1U : t->m_Bits <= 16 ? 2U : t->m_Bits <= 32 ? 4U : 8U;
    }
    FailUnsupported("non-scalar val_bytes");
    return 0;
}

void FunctionEncoder::LoadI128(Ref r, Reg dstLo, Reg dstHi)
{
    if (!IsFnRef(r))
    {
        FailUnsupported("unexpected non-fn ref for i128");
        return;
    }
    const auto& fv = m_Function.m_Vals[DecodeIdx(r)];
    if (fv.m_Kind == ValKind::ImmInt)
    {
        m_Assembler.MovImm64(dstLo, fv.m_Imm);
        m_Assembler.MovImm64(dstHi, fv.m_ImmHi);
        return;
    }
    if (fv.m_Kind == ValKind::Poison)
    {
        m_Assembler.XorR32R32(dstLo, dstLo);
        m_Assembler.XorR32R32(dstHi, dstHi);
        return;
    }
    if (fv.m_Kind == ValKind::Slot)
    {
        m_Assembler.LoadMem(8, dstLo, Reg::Rbp, -fv.m_RbpOff);
        m_Assembler.LoadMem(8, dstHi, Reg::Rbp, -fv.m_RbpOff + 8);
        return;
    }
    FailUnsupported("unexpected ValKind for i128");
}

void FunctionEncoder::StoreSlotI128(uint32_t vIdx, Reg srcLo, Reg srcHi)
{
    const auto& fv = m_Function.m_Vals[vIdx];
    m_Assembler.StoreMem(8, Reg::Rbp, -fv.m_RbpOff, srcLo);
    m_Assembler.StoreMem(8, Reg::Rbp, -fv.m_RbpOff + 8, srcHi);
}

void FunctionEncoder::EmitSymAddr(Reg dst, const std::string& sym, int64_t addend)
{
    if (!m_Environment.m_IsWindows && !m_Environment.m_LocalSymbols.contains(sym))
    {
        m_Assembler.MovGotSym(dst, sym, addend);
    }
    else
    {
        m_Assembler.LeaRipSym(dst, sym, addend);
    }
}

void FunctionEncoder::LoadScalarGpr(Ref r, IrType t, Reg dst)
{
    if (t->m_Kind == IrTypeNode::Kind::Int && t->m_Bits > 64)
    {
        FailUnsupported("integer width > 64 in load_scalar_gpr");
        return;
    }
    if (IsModRef(r))
    {
        const auto& mv = m_Environment.m_ModuleValues[DecodeIdx(r)];
        if (mv.m_Kind == ModVal::Kind::NullPtr)
        {
            m_Assembler.XorR32R32(dst, dst);
        }
        else
        {
            EmitSymAddr(dst, mv.m_Symbol, 0);
        }
        return;
    }
    const auto& fv = m_Function.m_Vals[DecodeIdx(r)];
    switch (fv.m_Kind)
    {
    case ValKind::ImmInt:
        m_Assembler.MovImm64(dst, fv.m_Imm);
        return;
    case ValKind::Poison:
        m_Assembler.XorR32R32(dst, dst);
        return;
    case ValKind::AllocaPtr:
        m_Assembler.LeaMem(dst, Reg::Rbp, -fv.m_RbpOff);
        return;
    case ValKind::GlobalAddr:
        EmitSymAddr(dst, fv.m_Sym, fv.m_Addend);
        return;
    case ValKind::Slot:
        m_Assembler.LoadMem(ValBytes(t), dst, Reg::Rbp, -fv.m_RbpOff);
        return;
    case ValKind::ImmFloat:
        m_Assembler.MovImm64(dst, fv.m_Imm);
        return;
    }
}

void FunctionEncoder::LoadFpXmm(Ref r, bool isF64, Xmm dst, Reg scratchGpr)
{
    if (IsFnRef(r))
    {
        const auto& fv = m_Function.m_Vals[DecodeIdx(r)];
        if (fv.m_Kind == ValKind::ImmFloat)
        {
            m_Assembler.MovImm64(scratchGpr, fv.m_Imm);
            m_Assembler.MovXmmGpr(isF64, dst, scratchGpr);
            return;
        }
        if (fv.m_Kind == ValKind::Poison)
        {
            m_Assembler.XorR32R32(scratchGpr, scratchGpr);
            m_Assembler.MovXmmGpr(isF64, dst, scratchGpr);
            return;
        }
        if (fv.m_Kind == ValKind::Slot)
        {
            m_Assembler.MovfpLoad(isF64, dst, Reg::Rbp, -fv.m_RbpOff);
            return;
        }
    }
    FailUnsupported("unexpected fp operand kind");
}

void FunctionEncoder::StoreSlotGpr(uint32_t vIdx, IrType t, Reg src)
{
    const auto& fv = m_Function.m_Vals[vIdx];
    m_Assembler.StoreMem(ValBytes(t), Reg::Rbp, -fv.m_RbpOff, src);
}

void FunctionEncoder::StoreSlotFp(uint32_t vIdx, bool isF64, Xmm src)
{
    const auto& fv = m_Function.m_Vals[vIdx];
    m_Assembler.MovfpStore(isF64, Reg::Rbp, -fv.m_RbpOff, src);
}

// Copy `n` bytes from [src_ptr] to [dst_ptr] (clobbers RDI, RSI, RCX, RAX).
void FunctionEncoder::EmitCopyBytes(Reg dstPtr, Reg srcPtr, uint64_t n)
{
    if (n == 0)
    {
        return;
    }
    if (n <= 64)
    {
        uint64_t off = 0;
        while (off + 8 <= n)
        {
            m_Assembler.LoadMem(8, Reg::Rax, srcPtr, static_cast<int32_t>(off));
            m_Assembler.StoreMem(8, dstPtr, static_cast<int32_t>(off), Reg::Rax);
            off += 8;
        }
        if (off + 4 <= n)
        {
            m_Assembler.LoadMem(4, Reg::Rax, srcPtr, static_cast<int32_t>(off));
            m_Assembler.StoreMem(4, dstPtr, static_cast<int32_t>(off), Reg::Rax);
            off += 4;
        }
        if (off + 2 <= n)
        {
            m_Assembler.LoadMem(2, Reg::Rax, srcPtr, static_cast<int32_t>(off));
            m_Assembler.StoreMem(2, dstPtr, static_cast<int32_t>(off), Reg::Rax);
            off += 2;
        }
        if (off + 1 <= n)
        {
            m_Assembler.LoadMem(1, Reg::Rax, srcPtr, static_cast<int32_t>(off));
            m_Assembler.StoreMem(1, dstPtr, static_cast<int32_t>(off), Reg::Rax);
        }
        return;
    }
    if (dstPtr == Reg::Rsi && srcPtr == Reg::Rdi)
    {
        m_Assembler.MovR64R64(Reg::R10, srcPtr);
        m_Assembler.MovR64R64(Reg::Rdi, dstPtr);
        m_Assembler.MovR64R64(Reg::Rsi, Reg::R10);
    }
    else if (dstPtr == Reg::Rsi)
    {
        m_Assembler.MovR64R64(Reg::Rdi, dstPtr);
        m_Assembler.MovR64R64(Reg::Rsi, srcPtr);
    }
    else
    {
        m_Assembler.MovR64R64(Reg::Rsi, srcPtr);
        m_Assembler.MovR64R64(Reg::Rdi, dstPtr);
    }
    m_Assembler.MovImm64(Reg::Rcx, n);
    m_Assembler.Cld();
    m_Assembler.RepMovsb();
}

// Zero `n` bytes at [dst_ptr] (clobbers RDI, RCX, RAX).
void FunctionEncoder::EmitZeroBytes(Reg dstPtr, uint64_t n)
{
    if (n == 0)
    {
        return;
    }
    m_Assembler.XorR32R32(Reg::Rax, Reg::Rax);
    if (n <= 64)
    {
        uint64_t off = 0;
        while (off + 8 <= n)
        {
            m_Assembler.StoreMem(8, dstPtr, static_cast<int32_t>(off), Reg::Rax);
            off += 8;
        }
        if (off + 4 <= n)
        {
            m_Assembler.StoreMem(4, dstPtr, static_cast<int32_t>(off), Reg::Rax);
            off += 4;
        }
        if (off + 2 <= n)
        {
            m_Assembler.StoreMem(2, dstPtr, static_cast<int32_t>(off), Reg::Rax);
            off += 2;
        }
        if (off + 1 <= n)
        {
            m_Assembler.StoreMem(1, dstPtr, static_cast<int32_t>(off), Reg::Rax);
        }
        return;
    }
    m_Assembler.MovR64R64(Reg::Rdi, dstPtr);
    m_Assembler.MovImm64(Reg::Rcx, n);
    m_Assembler.Cld();
    m_Assembler.RepStosb();
}

// Copy arbitrary value `src` of type `t` into memory at `[dst_base +
// dst_disp]`.
void FunctionEncoder::StoreValToMem(Ref src, IrType t, Reg dstBase, int32_t dstDisp)
{
    if (IsFpType(t))
    {
        LoadFpXmm(src, t->m_Kind == IrTypeNode::Kind::Double, Xmm::Xmm0, Reg::Rax);
        m_Assembler.MovfpStore(t->m_Kind == IrTypeNode::Kind::Double, dstBase, dstDisp, Xmm::Xmm0);
        return;
    }
    if (IsI128(t))
    {
        LoadI128(src, Reg::Rax, Reg::Rdx);
        m_Assembler.StoreMem(8, dstBase, dstDisp, Reg::Rax);
        m_Assembler.StoreMem(8, dstBase, dstDisp + 8, Reg::Rdx);
        return;
    }
    if (IsScalarType(t))
    {
        LoadScalarGpr(src, t, Reg::Rax);
        m_Assembler.StoreMem(ValBytes(t), dstBase, dstDisp, Reg::Rax);
        return;
    }
    const uint64_t k_Sz = m_Environment.m_Types.AllocSize(t);
    if (k_Sz == 0)
    {
        return;
    }
    if (IsFnRef(src) && m_Function.m_Vals[DecodeIdx(src)].m_Kind == ValKind::Poison)
    {
        m_Assembler.LeaMem(Reg::R10, dstBase, dstDisp);
        EmitZeroBytes(Reg::R10, k_Sz);
        return;
    }
    if (!IsFnRef(src) || m_Function.m_Vals[DecodeIdx(src)].m_Kind != ValKind::Slot)
    {
        FailUnsupported("unsupported aggregate source ref");
        return;
    }
    const int32_t k_SrcOff = m_Function.m_Vals[DecodeIdx(src)].m_RbpOff;
    m_Assembler.LeaMem(Reg::R10, dstBase, dstDisp);
    m_Assembler.LeaMem(Reg::R11, Reg::Rbp, -k_SrcOff);
    EmitCopyBytes(Reg::R10, Reg::R11, k_Sz);
}

} // namespace Agni::X64
