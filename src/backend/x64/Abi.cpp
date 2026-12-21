#include "backend/x64/Abi.hpp"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <string>
#include <utility>

#include "backend/x64/Registers.hpp"
#include "backend/x64/ValueTypes.hpp"
#include "ir/Builder.hpp"

namespace Agni::X64
{

using Lowering::Attribute;
using Lowering::Attributes;
using Lowering::Callee;
using Lowering::IrType;
using Lowering::IrTypeNode;
using Lowering::IrTypes;

namespace
{
auto CheckParamAttrs(const Attributes& attrs) -> std::expected<void, std::string>
{
    if (attrs.m_Byval || attrs.m_StackAlign != 0)
    {
        return std::unexpected("byval/alignstack ABI attribute not supported in fast_x64");
    }
    for (const auto k_K : attrs.m_Kinds)
    {
        if (k_K == Attribute::InReg)
        {
            return std::unexpected("inreg attribute not supported in fast_x64");
        }
    }
    return {};
}

void AssignWindowsArguments(AbiCallPlan& plan)
{
    static constexpr Reg k_WinInt[4] = {Reg::Rcx, Reg::Rdx, Reg::R8, Reg::R9};
    static constexpr Xmm k_WinFp[4] = {Xmm::Xmm0, Xmm::Xmm1, Xmm::Xmm2, Xmm::Xmm3};
    uint32_t slot = 0;
    for (auto& leaf : plan.m_Leaves)
    {
        if (slot < 4)
        {
            leaf.m_InReg = true;
            leaf.m_Reg = leaf.m_IsFp ? static_cast<uint8_t>(k_WinFp[slot]) : static_cast<uint8_t>(k_WinInt[slot]);
        }
        else
        {
            leaf.m_InReg = false;
            leaf.m_StackSlot = static_cast<int32_t>(slot - 4);
        }
        ++slot;
    }
    const uint32_t k_StackSlots = slot > 4 ? (slot - 4) : 0;
    plan.m_OutgoingBytes = 32U + k_StackSlots * 8U;
}

void AssignSystemVArguments(AbiCallPlan& plan)
{
    static constexpr Reg k_SysVInt[6] = {Reg::Rdi, Reg::Rsi, Reg::Rdx, Reg::Rcx, Reg::R8, Reg::R9};
    static constexpr Xmm k_SysVFp[8] = {Xmm::Xmm0, Xmm::Xmm1, Xmm::Xmm2, Xmm::Xmm3,
                                        Xmm::Xmm4, Xmm::Xmm5, Xmm::Xmm6, Xmm::Xmm7};
    uint32_t ic = 0;
    uint32_t fc = 0;
    uint32_t stackSlots = 0;
    for (size_t i = 0; i < plan.m_Leaves.size(); ++i)
    {
        auto& leaf = plan.m_Leaves[i];
        if (leaf.m_I128Half == 1 && i + 1 < plan.m_Leaves.size() && plan.m_Leaves[i + 1].m_I128Half == 2)
        {
            auto& hi = plan.m_Leaves[i + 1];
            if (ic + 2 <= 6)
            {
                leaf.m_InReg = true;
                leaf.m_Reg = static_cast<uint8_t>(k_SysVInt[ic++]);
                hi.m_InReg = true;
                hi.m_Reg = static_cast<uint8_t>(k_SysVInt[ic++]);
            }
            else
            {
                if (stackSlots & 1U)
                {
                    ++stackSlots; // 16-byte stack alignment for i128 on SysV
                }
                leaf.m_InReg = false;
                leaf.m_StackSlot = static_cast<int32_t>(stackSlots++);
                hi.m_InReg = false;
                hi.m_StackSlot = static_cast<int32_t>(stackSlots++);
            }
            ++i;
        }
        else if (leaf.m_IsFp)
        {
            if (fc < 8)
            {
                leaf.m_InReg = true;
                leaf.m_Reg = static_cast<uint8_t>(k_SysVFp[fc++]);
            }
            else
            {
                leaf.m_InReg = false;
                leaf.m_StackSlot = static_cast<int32_t>(stackSlots++);
            }
        }
        else
        {
            if (ic < 6)
            {
                leaf.m_InReg = true;
                leaf.m_Reg = static_cast<uint8_t>(k_SysVInt[ic++]);
            }
            else
            {
                leaf.m_InReg = false;
                leaf.m_StackSlot = static_cast<int32_t>(stackSlots++);
            }
        }
    }
    plan.m_XmmArgs = static_cast<uint8_t>(fc);
    plan.m_OutgoingBytes = stackSlots * 8U;
}

} // namespace

auto PlanReturnAbi(const IrTypes& types, const Callee& callee) -> std::expected<AbiReturnPlan, std::string>
{
    if (callee.m_CallConv != 0)
    {
        return std::unexpected("non-default calling convention not supported in fast_x64");
    }
    if (auto ok = CheckParamAttrs(callee.m_ResultAttributes); !ok)
    {
        return std::unexpected(std::move(ok).error());
    }
    for (const auto& pa : callee.m_ParamAttributes)
    {
        if (auto ok = CheckParamAttrs(pa); !ok)
        {
            return std::unexpected(std::move(ok).error());
        }
    }
    if (auto ok = CheckSupportedType(types, callee.m_Result); !ok)
    {
        return std::unexpected(std::move(ok).error());
    }
    for (const auto k_Pt : callee.m_Params)
    {
        if (auto ok = CheckSupportedType(types, k_Pt); !ok)
        {
            return std::unexpected(std::move(ok).error());
        }
    }
    AbiReturnPlan plan;
    if (callee.m_Result->m_Kind == IrTypeNode::Kind::Void)
    {
        plan.m_IsVoid = true;
        return plan;
    }
    if (IsI128(callee.m_Result))
    {
        plan.m_IsVoid = false;
        plan.m_IsStruct = false;
        plan.m_Leaves.push_back({types.I64(), 0, false, 0});
        plan.m_Leaves.push_back({types.I64(), 8, false, 1});
        return plan;
    }
    if (IsScalarType(callee.m_Result))
    {
        plan.m_IsVoid = false;
        plan.m_IsStruct = false;
        plan.m_Leaves.push_back({callee.m_Result, 0, IsFpType(callee.m_Result), 0});
        return plan;
    }
    if (callee.m_Result->m_Kind == IrTypeNode::Kind::Struct || callee.m_Result->m_Kind == IrTypeNode::Kind::Array)
    {
        plan.m_IsVoid = false;
        plan.m_IsStruct = true;
        uint8_t intIdx = 0;
        uint8_t fpIdx = 0;
        auto collectRet = [&](auto& self, IrType t, uint64_t baseOff) -> std::expected<void, std::string>
        {
            if (IrTypes::IsAlignMarker(t))
            {
                return {};
            }
            if (IsI128(t))
            {
                if (intIdx + 2 > 3)
                {
                    return std::unexpected("aggregate return with >3 int leaves -> LLVM fallback");
                }
                plan.m_Leaves.push_back({types.I64(), baseOff, false, intIdx++});
                plan.m_Leaves.push_back({types.I64(), baseOff + 8, false, intIdx++});
                return {};
            }
            if (IsScalarType(t))
            {
                if (IsFpType(t))
                {
                    if (fpIdx >= 4)
                    {
                        return std::unexpected("aggregate return with >4 float leaves -> LLVM fallback");
                    }
                    plan.m_Leaves.push_back({t, baseOff, true, fpIdx++});
                }
                else
                {
                    if (intIdx >= 3)
                    {
                        return std::unexpected("aggregate return with >3 int leaves -> LLVM fallback");
                    }
                    plan.m_Leaves.push_back({t, baseOff, false, intIdx++});
                }
                return {};
            }
            if (t->m_Kind == IrTypeNode::Kind::Struct)
            {
                const auto* fields = types.Fields(t);
                if (!fields)
                {
                    return std::unexpected("opaque struct return");
                }
                for (size_t i = 0; i < fields->size(); ++i)
                {
                    const IrType k_Ft = (*fields)[i];
                    if (IrTypes::IsAlignMarker(k_Ft))
                    {
                        continue;
                    }
                    auto off = PhysicalFieldOffset(types, t, i);
                    if (!off)
                    {
                        return std::unexpected(std::move(off).error());
                    }
                    if (auto ok = self(self, k_Ft, baseOff + *off); !ok)
                    {
                        return ok;
                    }
                }
                return {};
            }
            if (t->m_Kind == IrTypeNode::Kind::Array)
            {
                const uint64_t k_ElemSz = types.AllocSize(t->m_Element);
                for (uint64_t i = 0; i < t->m_Length; ++i)
                {
                    if (auto ok = self(self, t->m_Element, baseOff + i * k_ElemSz); !ok)
                    {
                        return ok;
                    }
                }
                return {};
            }
            return std::unexpected("unsupported return type in fast_x64");
        };
        if (auto ok = collectRet(collectRet, callee.m_Result, 0); !ok)
        {
            return std::unexpected(std::move(ok).error());
        }
        if (plan.m_Leaves.empty())
        {
            plan.m_IsVoid = true;
        }
        return plan;
    }
    return std::unexpected("unsupported return type in fast_x64");
}

auto PlanCallAbi(const IrTypes& types, const Callee& callee, bool isWindows) -> std::expected<AbiCallPlan, std::string>
{
    AbiCallPlan plan;
    uint32_t pIdx = 0;
    const auto k_ExpandParam = [&](IrType pt, const Attributes* attrs) -> std::expected<void, std::string>
    {
        bool zext = false;
        bool sext = false;
        if (attrs)
        {
            for (const auto k_K : attrs->m_Kinds)
            {
                if (k_K == Attribute::ZeroExt)
                {
                    zext = true;
                }
                else if (k_K == Attribute::SignExt)
                {
                    sext = true;
                }
            }
        }
        if (IsI128(pt))
        {
            plan.m_Leaves.push_back({pIdx, 0, types.I64(), false, false, false, false, 0, 0, 1});
            plan.m_Leaves.push_back({pIdx, 8, types.I64(), false, false, false, false, 0, 0, 2});
            ++pIdx;
            return {};
        }
        if (IsScalarType(pt))
        {
            plan.m_Leaves.push_back({pIdx, 0, pt, IsFpType(pt),
                                     zext || (pt->m_Kind == IrTypeNode::Kind::Int && pt->m_Bits == 1), sext, false, 0,
                                     0, 0});
            ++pIdx;
            return {};
        }
        if (pt->m_Kind == IrTypeNode::Kind::Struct || pt->m_Kind == IrTypeNode::Kind::Array)
        {
            auto collectParam = [&](auto& self, IrType t, uint64_t baseOff) -> std::expected<void, std::string>
            {
                if (IrTypes::IsAlignMarker(t))
                {
                    return {};
                }
                if (IsI128(t))
                {
                    plan.m_Leaves.push_back({pIdx, baseOff, types.I64(), false, false, false, false, 0, 0, 1});
                    plan.m_Leaves.push_back({pIdx, baseOff + 8, types.I64(), false, false, false, false, 0, 0, 2});
                    return {};
                }
                if (IsScalarType(t))
                {
                    plan.m_Leaves.push_back({pIdx, baseOff, t, IsFpType(t),
                                             t->m_Kind == IrTypeNode::Kind::Int && t->m_Bits == 1, false, false, 0, 0,
                                             0});
                    return {};
                }
                if (t->m_Kind == IrTypeNode::Kind::Struct)
                {
                    const auto* fields = types.Fields(t);
                    if (!fields)
                    {
                        return std::unexpected("opaque struct parameter in fast_x64");
                    }
                    for (size_t i = 0; i < fields->size(); ++i)
                    {
                        const IrType k_Ft = (*fields)[i];
                        if (IrTypes::IsAlignMarker(k_Ft))
                        {
                            continue;
                        }
                        auto off = PhysicalFieldOffset(types, t, i);
                        if (!off)
                        {
                            return std::unexpected(std::move(off).error());
                        }
                        if (auto ok = self(self, k_Ft, baseOff + *off); !ok)
                        {
                            return ok;
                        }
                    }
                    return {};
                }
                if (t->m_Kind == IrTypeNode::Kind::Array)
                {
                    const uint64_t k_ElemSz = types.AllocSize(t->m_Element);
                    for (uint64_t i = 0; i < t->m_Length; ++i)
                    {
                        if (auto ok = self(self, t->m_Element, baseOff + i * k_ElemSz); !ok)
                        {
                            return ok;
                        }
                    }
                    return {};
                }
                return std::unexpected("unsupported parameter type in fast_x64");
            };
            if (auto ok = collectParam(collectParam, pt, 0); !ok)
            {
                return ok;
            }
            ++pIdx;
            return {};
        }
        return std::unexpected("unsupported parameter type in fast_x64");
    };

    if (callee.m_Sret)
    {
        if (auto ok = k_ExpandParam(types.Ptr(), nullptr); !ok)
        {
            return std::unexpected(std::move(ok).error());
        }
    }
    for (size_t i = 0; i < callee.m_Params.size(); ++i)
    {
        const Attributes* pa = i < callee.m_ParamAttributes.size() ? &callee.m_ParamAttributes[i] : nullptr;
        if (auto ok = k_ExpandParam(callee.m_Params[i], pa); !ok)
        {
            return std::unexpected(std::move(ok).error());
        }
    }

    if (isWindows)
    {
        AssignWindowsArguments(plan);
    }
    else
    {
        AssignSystemVArguments(plan);
    }
    return plan;
}

} // namespace Agni::X64
