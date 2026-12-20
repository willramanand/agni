#include "backend/x64/abi.h"
#include <cstddef>
#include <cstdint>
#include "backend/x64/registers.h"
#include "backend/x64/value_types.h"
#include "backend/x64/unsupported.h"
#include "lowering/builder.hpp"

namespace crux::x64 {

using lowering::Attribute;
using lowering::Attributes;
using lowering::Callee;
using lowering::IrType;
using lowering::IrTypeNode;
using lowering::IrTypes;

namespace {
void CheckParamAttrs(const Attributes& attrs) {
    if (attrs.byval || attrs.stack_align != 0) {
        Unsupported("byval/alignstack ABI attribute not supported in fast_x64");
    }
    for (const auto k : attrs.kinds) {
        if (k == Attribute::InReg) {
            Unsupported("inreg attribute not supported in fast_x64");
        }
    }
}

void AssignWindowsArguments(AbiCallPlan& plan) {
        static constexpr Reg kWinInt[4] = {kRcx, kRdx, kR8, kR9};
        static constexpr Xmm kWinFp[4] = {kXmm0, kXmm1, kXmm2, kXmm3};
        uint32_t slot = 0;
        for (auto& leaf : plan.leaves) {
            if (slot < 4) {
                leaf.in_reg = true;
                leaf.reg = leaf.is_fp ? static_cast<uint8_t>(kWinFp[slot])
                                      : static_cast<uint8_t>(kWinInt[slot]);
            } else {
                leaf.in_reg = false;
                leaf.stack_slot = static_cast<int32_t>(slot - 4);
            }
            ++slot;
        }
        const uint32_t stack_slots = slot > 4 ? (slot - 4) : 0;
        plan.outgoing_bytes = 32U + stack_slots * 8U;
}

void AssignSystemVArguments(AbiCallPlan& plan) {
        static constexpr Reg kSysVInt[6] = {kRdi, kRsi, kRdx, kRcx, kR8, kR9};
        static constexpr Xmm kSysVFp[8] = {kXmm0, kXmm1, kXmm2, kXmm3, kXmm4, kXmm5, kXmm6, kXmm7};
        uint32_t ic = 0, fc = 0, stack_slots = 0;
        for (size_t i = 0; i < plan.leaves.size(); ++i) {
            auto& leaf = plan.leaves[i];
            if (leaf.i128_half == 1 && i + 1 < plan.leaves.size() &&
                plan.leaves[i + 1].i128_half == 2) {
                auto& hi = plan.leaves[i + 1];
                if (ic + 2 <= 6) {
                    leaf.in_reg = true;
                    leaf.reg = static_cast<uint8_t>(kSysVInt[ic++]);
                    hi.in_reg = true;
                    hi.reg = static_cast<uint8_t>(kSysVInt[ic++]);
                } else {
                    if (stack_slots & 1U) {
                        ++stack_slots; // 16-byte stack alignment for i128 on SysV
                    }
                    leaf.in_reg = false;
                    leaf.stack_slot = static_cast<int32_t>(stack_slots++);
                    hi.in_reg = false;
                    hi.stack_slot = static_cast<int32_t>(stack_slots++);
                }
                ++i;
            } else if (leaf.is_fp) {
                if (fc < 8) {
                    leaf.in_reg = true;
                    leaf.reg = static_cast<uint8_t>(kSysVFp[fc++]);
                } else {
                    leaf.in_reg = false;
                    leaf.stack_slot = static_cast<int32_t>(stack_slots++);
                }
            } else {
                if (ic < 6) {
                    leaf.in_reg = true;
                    leaf.reg = static_cast<uint8_t>(kSysVInt[ic++]);
                } else {
                    leaf.in_reg = false;
                    leaf.stack_slot = static_cast<int32_t>(stack_slots++);
                }
            }
        }
        plan.xmm_args = static_cast<uint8_t>(fc);
        plan.outgoing_bytes = stack_slots * 8U;
}

}  // namespace

AbiReturnPlan PlanReturnAbi(const IrTypes& types, const Callee& callee) {
    if (callee.call_conv != 0) {
        Unsupported("non-default calling convention not supported in fast_x64");
    }
    CheckParamAttrs(callee.result_attributes);
    for (const auto& pa : callee.param_attributes) {
        CheckParamAttrs(pa);
    }
    CheckSupportedType(types, callee.result);
    for (const auto pt : callee.params) {
        CheckSupportedType(types, pt);
    }
    AbiReturnPlan plan;
    if (callee.result->kind == IrTypeNode::Void) {
        plan.is_void = true;
        return plan;
    }
    if (IsI128(callee.result)) {
        plan.is_void = false;
        plan.is_struct = false;
        plan.leaves.push_back({types.i64(), 0, false, 0});
        plan.leaves.push_back({types.i64(), 8, false, 1});
        return plan;
    }
    if (IsScalarType(callee.result)) {
        plan.is_void = false;
        plan.is_struct = false;
        plan.leaves.push_back({callee.result, 0, IsFpType(callee.result), 0});
        return plan;
    }
    if (callee.result->kind == IrTypeNode::Struct || callee.result->kind == IrTypeNode::Array) {
        plan.is_void = false;
        plan.is_struct = true;
        uint8_t int_idx = 0;
        uint8_t fp_idx = 0;
        auto collect_ret = [&](auto& self, IrType t, uint64_t base_off) -> void {
            if (IrTypes::is_align_marker(t)) {
                return;
            }
            if (IsI128(t)) {
                if (int_idx + 2 > 3) {
                    Unsupported("aggregate return with >3 int leaves -> LLVM fallback");
                }
                plan.leaves.push_back({types.i64(), base_off, false, int_idx++});
                plan.leaves.push_back({types.i64(), base_off + 8, false, int_idx++});
                return;
            }
            if (IsScalarType(t)) {
                if (IsFpType(t)) {
                    if (fp_idx >= 4) {
                        Unsupported("aggregate return with >4 float leaves -> LLVM fallback");
                    }
                    plan.leaves.push_back({t, base_off, true, fp_idx++});
                } else {
                    if (int_idx >= 3) {
                        Unsupported("aggregate return with >3 int leaves -> LLVM fallback");
                    }
                    plan.leaves.push_back({t, base_off, false, int_idx++});
                }
                return;
            }
            if (t->kind == IrTypeNode::Struct) {
                const auto* fields = types.fields(t);
                if (!fields) {
                    Unsupported("opaque struct return");
                }
                for (size_t i = 0; i < fields->size(); ++i) {
                    const IrType ft = (*fields)[i];
                    if (IrTypes::is_align_marker(ft)) {
                        continue;
                    }
                    self(self, ft, base_off + PhysicalFieldOffset(types, t, i));
                }
                return;
            }
            if (t->kind == IrTypeNode::Array) {
                const uint64_t elem_sz = types.alloc_size(t->element);
                for (uint64_t i = 0; i < t->length; ++i) {
                    self(self, t->element, base_off + i * elem_sz);
                }
                return;
            }
            Unsupported("unsupported return type in fast_x64");
        };
        collect_ret(collect_ret, callee.result, 0);
        if (plan.leaves.empty()) {
            plan.is_void = true;
        }
        return plan;
    }
    Unsupported("unsupported return type in fast_x64");
}

AbiCallPlan PlanCallAbi(const IrTypes& types, const Callee& callee, bool is_windows) {
    AbiCallPlan plan;
    uint32_t p_idx = 0;
    auto expand_param = [&](IrType pt, const Attributes* attrs) {
        bool zext = false, sext = false;
        if (attrs) {
            for (const auto k : attrs->kinds) {
                if (k == Attribute::ZeroExt) {
                    zext = true;
                } else if (k == Attribute::SignExt) {
                    sext = true;
                }
            }
        }
        if (IsI128(pt)) {
            plan.leaves.push_back({p_idx, 0, types.i64(), false, false, false, false, 0, 0, 1});
            plan.leaves.push_back({p_idx, 8, types.i64(), false, false, false, false, 0, 0, 2});
            ++p_idx;
            return;
        }
        if (IsScalarType(pt)) {
            plan.leaves.push_back({p_idx, 0, pt, IsFpType(pt),
                                   zext || (pt->kind == IrTypeNode::Int && pt->bits == 1), sext,
                                   false, 0, 0, 0});
            ++p_idx;
            return;
        }
        if (pt->kind == IrTypeNode::Struct || pt->kind == IrTypeNode::Array) {
            auto collect_param = [&](auto& self, IrType t, uint64_t base_off) -> void {
                if (IrTypes::is_align_marker(t)) {
                    return;
                }
                if (IsI128(t)) {
                    plan.leaves.push_back(
                        {p_idx, base_off, types.i64(), false, false, false, false, 0, 0, 1});
                    plan.leaves.push_back(
                        {p_idx, base_off + 8, types.i64(), false, false, false, false, 0, 0, 2});
                    return;
                }
                if (IsScalarType(t)) {
                    plan.leaves.push_back({p_idx, base_off, t, IsFpType(t),
                                           t->kind == IrTypeNode::Int && t->bits == 1, false, false,
                                           0, 0, 0});
                    return;
                }
                if (t->kind == IrTypeNode::Struct) {
                    const auto* fields = types.fields(t);
                    if (!fields) {
                        Unsupported("opaque struct parameter in fast_x64");
                    }
                    for (size_t i = 0; i < fields->size(); ++i) {
                        const IrType ft = (*fields)[i];
                        if (IrTypes::is_align_marker(ft)) {
                            continue;
                        }
                        self(self, ft, base_off + PhysicalFieldOffset(types, t, i));
                    }
                    return;
                }
                if (t->kind == IrTypeNode::Array) {
                    const uint64_t elem_sz = types.alloc_size(t->element);
                    for (uint64_t i = 0; i < t->length; ++i) {
                        self(self, t->element, base_off + i * elem_sz);
                    }
                    return;
                }
                Unsupported("unsupported parameter type in fast_x64");
            };
            collect_param(collect_param, pt, 0);
            ++p_idx;
            return;
        }
        Unsupported("unsupported parameter type in fast_x64");
    };

    if (callee.sret) {
        expand_param(types.ptr(), nullptr);
    }
    for (size_t i = 0; i < callee.params.size(); ++i) {
        const Attributes* pa =
            i < callee.param_attributes.size() ? &callee.param_attributes[i] : nullptr;
        expand_param(callee.params[i], pa);
    }

    if (is_windows) {
        AssignWindowsArguments(plan);
    } else {
        AssignSystemVArguments(plan);
    }
    return plan;
}

}  // namespace crux::x64
