#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <utility>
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

using Lowering::AtomicRmw;
using Lowering::IrType;
using Lowering::IrTypeNode;
using Lowering::Ref;

void FunctionEncoder::EmitAtomicRmw(const FastInst& inst)
{
    const unsigned k_B = ValBytes(inst.m_Type);
    const auto k_Rmw = static_cast<AtomicRmw>(inst.m_Op);
    LoadScalarGpr(inst.m_A, m_Environment.m_Types.Ptr(), Reg::R9);
    LoadScalarGpr(inst.m_B, inst.m_Type, Reg::Rcx);
    if (k_Rmw == AtomicRmw::Xchg)
    {
        m_Assembler.XchgMemR(k_B, Reg::R9, 0, Reg::Rcx);
        StoreSlotGpr(inst.m_Result, inst.m_Type, Reg::Rcx);
    }
    else if (k_Rmw == AtomicRmw::Add)
    {
        m_Assembler.LockXaddMemR(k_B, Reg::R9, 0, Reg::Rcx);
        StoreSlotGpr(inst.m_Result, inst.m_Type, Reg::Rcx);
    }
    else if (k_Rmw == AtomicRmw::Sub)
    {
        m_Assembler.NegR(k_B, Reg::Rcx);
        m_Assembler.LockXaddMemR(k_B, Reg::R9, 0, Reg::Rcx);
        StoreSlotGpr(inst.m_Result, inst.m_Type, Reg::Rcx);
    }
    else
    {
        // CAS retry loop: RAX = old, RDX = desired, RCX = rhs, R9 = ptr
        m_Assembler.LoadMem(k_B, Reg::Rax, Reg::R9, 0);
        const uint32_t k_Retry = m_Assembler.NewLabel();
        m_Assembler.Bind(k_Retry);
        m_Assembler.MovR64R64(Reg::Rdx, Reg::Rax);
        switch (k_Rmw)
        {
        case AtomicRmw::And:
            m_Assembler.AndRr(k_B, Reg::Rdx, Reg::Rcx);
            break;
        case AtomicRmw::Or:
            m_Assembler.OrRr(k_B, Reg::Rdx, Reg::Rcx);
            break;
        case AtomicRmw::Xor:
            m_Assembler.XorRr(k_B, Reg::Rdx, Reg::Rcx);
            break;
        case AtomicRmw::Nand:
            m_Assembler.AndRr(k_B, Reg::Rdx, Reg::Rcx);
            m_Assembler.NotR(k_B, Reg::Rdx);
            break;
        case AtomicRmw::Min:
        {
            const uint32_t k_Keep = m_Assembler.NewLabel();
            m_Assembler.CmpRr(k_B, Reg::Rcx, Reg::Rdx);
            m_Assembler.Jcc(Cc::CcGe, k_Keep);
            m_Assembler.MovR64R64(Reg::Rdx, Reg::Rcx);
            m_Assembler.Bind(k_Keep);
            break;
        }
        case AtomicRmw::Max:
        {
            const uint32_t k_Keep = m_Assembler.NewLabel();
            m_Assembler.CmpRr(k_B, Reg::Rcx, Reg::Rdx);
            m_Assembler.Jcc(Cc::CcLe, k_Keep);
            m_Assembler.MovR64R64(Reg::Rdx, Reg::Rcx);
            m_Assembler.Bind(k_Keep);
            break;
        }
        case AtomicRmw::UMin:
        {
            const uint32_t k_Keep = m_Assembler.NewLabel();
            m_Assembler.CmpRr(k_B, Reg::Rcx, Reg::Rdx);
            m_Assembler.Jcc(Cc::CcAe, k_Keep);
            m_Assembler.MovR64R64(Reg::Rdx, Reg::Rcx);
            m_Assembler.Bind(k_Keep);
            break;
        }
        case AtomicRmw::UMax:
        {
            const uint32_t k_Keep = m_Assembler.NewLabel();
            m_Assembler.CmpRr(k_B, Reg::Rcx, Reg::Rdx);
            m_Assembler.Jcc(Cc::CcBe, k_Keep);
            m_Assembler.MovR64R64(Reg::Rdx, Reg::Rcx);
            m_Assembler.Bind(k_Keep);
            break;
        }
        case AtomicRmw::Xchg:
        case AtomicRmw::Add:
        case AtomicRmw::Sub:
            FailUnsupported("unsupported atomic_rmw op");
            return;
        }
        m_Assembler.LockCmpxchgMemR(k_B, Reg::R9, 0, Reg::Rdx);
        m_Assembler.Jcc(Cc::CcNe, k_Retry);
        StoreSlotGpr(inst.m_Result, inst.m_Type, Reg::Rax);
    }
}

void FunctionEncoder::EmitGep(const FastInst& inst)
{
    LoadScalarGpr(inst.m_A, m_Environment.m_Types.Ptr(), Reg::Rax);
    IrType curTy = inst.m_Type2;
    for (size_t i = 0; i < inst.m_GepIndices.size(); ++i)
    {
        const IrType k_IdxTy = inst.m_GepIndices[i].first;
        const Ref k_IdxRef = inst.m_GepIndices[i].second;
        uint64_t stride = 0;
        if (i == 0)
        {
            stride = m_Environment.m_Types.AllocSize(curTy);
        }
        else if (curTy->m_Kind == IrTypeNode::Kind::Array)
        {
            curTy = curTy->m_Element;
            stride = m_Environment.m_Types.AllocSize(curTy);
        }
        else if (curTy->m_Kind == IrTypeNode::Kind::Struct)
        {
            const auto& fv = m_Function.m_Vals[DecodeIdx(k_IdxRef)];
            const auto k_Fi = static_cast<size_t>(fv.m_Imm);
            const auto k_Foff = PhysicalFieldOffset(m_Environment.m_Types, curTy, k_Fi);
            if (!k_Foff)
            {
                FailUnsupported(k_Foff.error());
                return;
            }
            if (*k_Foff != 0)
            {
                if (*k_Foff > static_cast<uint64_t>(std::numeric_limits<int32_t>::max()))
                {
                    FailUnsupported("struct field offset exceeds int32");
                    return;
                }
                m_Assembler.AddR64Imm32(Reg::Rax, static_cast<int32_t>(*k_Foff));
            }
            curTy = (*m_Environment.m_Types.Fields(curTy))[k_Fi];
            continue;
        }
        if (stride == 0)
        {
            continue;
        }
        if (IsFnRef(k_IdxRef) && m_Function.m_Vals[DecodeIdx(k_IdxRef)].m_IsConstInt)
        {
            const auto& fv = m_Function.m_Vals[DecodeIdx(k_IdxRef)];
            int64_t ci = 0;
            if (fv.m_Type->m_Bits == 64)
            {
                ci = static_cast<int64_t>(fv.m_Imm);
            }
            else if (fv.m_Type->m_Bits == 32)
            {
                ci = static_cast<int32_t>(fv.m_Imm);
            }
            else if (fv.m_Type->m_Bits == 16)
            {
                ci = static_cast<int16_t>(fv.m_Imm);
            }
            else if (fv.m_Type->m_Bits == 8)
            {
                const uint8_t k_U8 = static_cast<uint8_t>(fv.m_Imm);
                ci = (k_U8 & 0x80U) ? (static_cast<int64_t>(k_U8) - 256) : static_cast<int64_t>(k_U8);
            }
            else if (fv.m_Type->m_Bits == 1)
            {
                ci = (fv.m_Imm & 1ULL) ? -1LL : 0LL;
            }
            else
            {
                FailUnsupported("unsupported GEP index width");
                return;
            }
            const int64_t k_ByteOff = static_cast<int64_t>(static_cast<uint64_t>(ci) * stride);
            if (k_ByteOff != 0)
            {
                if (k_ByteOff >= std::numeric_limits<int32_t>::min() &&
                    k_ByteOff <= std::numeric_limits<int32_t>::max())
                {
                    m_Assembler.AddR64Imm32(Reg::Rax, static_cast<int32_t>(k_ByteOff));
                }
                else
                {
                    m_Assembler.MovImm64(Reg::Rcx, static_cast<uint64_t>(k_ByteOff));
                    m_Assembler.AddRr(8, Reg::Rax, Reg::Rcx);
                }
            }
        }
        else
        {
            LoadScalarGpr(k_IdxRef, k_IdxTy, Reg::Rcx);
            if (k_IdxTy->m_Bits == 32)
            {
                m_Assembler.MovsxR64R32(Reg::Rcx, Reg::Rcx);
            }
            else if (k_IdxTy->m_Bits == 16)
            {
                m_Assembler.MovsxR64R16(Reg::Rcx, Reg::Rcx);
            }
            else if (k_IdxTy->m_Bits == 8)
            {
                m_Assembler.MovsxR64R8(Reg::Rcx, Reg::Rcx);
            }
            else if (k_IdxTy->m_Bits == 1)
            {
                m_Assembler.AndR64Imm32(Reg::Rcx, 1);
                m_Assembler.NegR64(Reg::Rcx);
            }
            else if (k_IdxTy->m_Bits != 64)
            {
                FailUnsupported("unsupported GEP index width");
                return;
            }
            if (stride != 1)
            {
                m_Assembler.MovImm64(Reg::Rdx, stride);
                m_Assembler.ImulRr(8, Reg::Rcx, Reg::Rdx);
            }
            m_Assembler.AddRr(8, Reg::Rax, Reg::Rcx);
        }
    }
    StoreSlotGpr(inst.m_Result, m_Environment.m_Types.Ptr(), Reg::Rax);
}

} // namespace Agni::X64
