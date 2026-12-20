#include "backend/x64/function_encoder.h"
#include "backend/x64/function.h"
#include "backend/x64/function_ir.h"
#include "backend/x64/bytes.h"
#include "backend/x64/registers.h"
#include "backend/x64/value_types.h"
#include "backend/x64/abi.h"
#include "backend/x64/unsupported.h"
#include "lowering/builder.hpp"
#include <cstddef>
#include <cstdint>
#include <algorithm>
#include <limits>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace crux::x64 {

using lowering::IrType;
using lowering::IrTypeNode;
using lowering::Ref;

// Helper to emit a direct or indirect call
void FunctionEncoder::EmitCall(const FastInst& inst, bool is_indirect) {
            const auto call_plan = PlanCallAbi(environment_.types, inst.callee, environment_.is_windows);
            const auto call_ret_plan = PlanReturnAbi(environment_.types, inst.callee);

            // Build expanded Ref vector matching call_plan param_index (sret first if present)
            std::vector<Ref> all_args;
            all_args.reserve(inst.args.size() + (inst.callee.sret ? 1 : 0));
            if (inst.callee.sret) {
                all_args.push_back(inst.c);
            }
            for (const auto arg : inst.args) {
                all_args.push_back(arg);
            }

            // Helper to load one ABI param leaf into a target GPR or XMM
            auto load_arg_leaf_gpr = [&](const AbiParamLeaf& leaf, Reg dst) {
                const Ref arg = all_args[leaf.param_index];
                const IrType orig_ty =
                    (inst.callee.sret && leaf.param_index == 0)
                        ? environment_.types.ptr()
                        : inst.callee.params[leaf.param_index - (inst.callee.sret ? 1 : 0)];
                if (orig_ty->kind == IrTypeNode::Struct || orig_ty->kind == IrTypeNode::Array) {
                    const auto& fv = function_.vals[DecodeIdx(arg)];
                    if (fv.kind == ValKind::kPoison) {
                        assembler_.XorR32R32(dst, dst);
                    } else {
                        assembler_.LoadMem(ValBytes(leaf.type), dst, kRbp,
                                   -fv.rbp_off + static_cast<int32_t>(leaf.field_offset));
                    }
                } else if (IsI128(orig_ty)) {
                    const auto& fv = function_.vals[DecodeIdx(arg)];
                    if (fv.kind == ValKind::kImmInt) {
                        assembler_.MovImm64(dst, leaf.field_offset == 0 ? fv.imm : fv.imm_hi);
                    } else if (fv.kind == ValKind::kPoison) {
                        assembler_.XorR32R32(dst, dst);
                    } else if (fv.kind == ValKind::kSlot) {
                        assembler_.LoadMem(8, dst, kRbp,
                                   -fv.rbp_off + static_cast<int32_t>(leaf.field_offset));
                    } else {
                        Unsupported("unexpected i128 call arg kind");
                    }
                } else {
                    LoadScalarGpr(arg, leaf.type, dst);
                }
                if (leaf.zext) {
                    if (leaf.type->kind == IrTypeNode::Int && leaf.type->bits == 1) {
                        assembler_.AndR64Imm32(dst, 1);
                    } else if (leaf.type->kind == IrTypeNode::Int && leaf.type->bits == 8) {
                        assembler_.MovzxR64R8(dst, dst);
                    } else if (leaf.type->kind == IrTypeNode::Int && leaf.type->bits == 16) {
                        assembler_.MovzxR64R16(dst, dst);
                    }
                } else if (leaf.sext) {
                    if (leaf.type->kind == IrTypeNode::Int && leaf.type->bits == 8) {
                        assembler_.MovsxR64R8(dst, dst);
                    } else if (leaf.type->kind == IrTypeNode::Int && leaf.type->bits == 16) {
                        assembler_.MovsxR64R16(dst, dst);
                    }
                }
            };

            auto load_arg_leaf_fp = [&](const AbiParamLeaf& leaf, Xmm dst) {
                const Ref arg = all_args[leaf.param_index];
                const IrType orig_ty =
                    (inst.callee.sret && leaf.param_index == 0)
                        ? environment_.types.ptr()
                        : inst.callee.params[leaf.param_index - (inst.callee.sret ? 1 : 0)];
                const bool is_f64 = leaf.type->kind == IrTypeNode::Double;
                if (orig_ty->kind == IrTypeNode::Struct || orig_ty->kind == IrTypeNode::Array) {
                    const auto& fv = function_.vals[DecodeIdx(arg)];
                    if (fv.kind == ValKind::kPoison) {
                        assembler_.XorR32R32(kRax, kRax);
                        assembler_.MovXmmGpr(is_f64, dst, kRax);
                    } else {
                        assembler_.MovfpLoad(is_f64, dst, kRbp,
                                     -fv.rbp_off + static_cast<int32_t>(leaf.field_offset));
                    }
                } else {
                    LoadFpXmm(arg, is_f64, dst, kRax);
                }
            };

            // 1. Place all stack arguments first (so we can freely use RAX / XMM0)
            for (const auto& leaf : call_plan.leaves) {
                if (leaf.in_reg) {
                    continue;
                }
                const int32_t out_disp = (environment_.is_windows ? 32 : 0) + leaf.stack_slot * 8;
                if (leaf.is_fp) {
                    load_arg_leaf_fp(leaf, kXmm0);
                    assembler_.MovfpStore(leaf.type->kind == IrTypeNode::Double, kRsp, out_disp, kXmm0);
                } else {
                    load_arg_leaf_gpr(leaf, kRax);
                    assembler_.StoreMem(8, kRsp, out_disp, kRax);
                }
            }

            // 2. Load indirect target into R11 (never an argument register on Win64 or SysV!)
            if (is_indirect) {
                LoadScalarGpr(inst.a, environment_.types.ptr(), kR11);
            }

            // 3. Load all register arguments (note: load FP regs first since load_fp_xmm uses RAX!)
            for (const auto& leaf : call_plan.leaves) {
                if (leaf.in_reg && leaf.is_fp) {
                    load_arg_leaf_fp(leaf, static_cast<Xmm>(leaf.reg));
                }
            }
            for (const auto& leaf : call_plan.leaves) {
                if (leaf.in_reg && !leaf.is_fp) {
                    load_arg_leaf_gpr(leaf, static_cast<Reg>(leaf.reg));
                }
            }

            // 4. Variadic call ABI fixups after all argument loads that can use RAX as scratch.
            // An indirect target is already safe in R11.
            if (inst.callee.variadic) {
                if (environment_.is_windows) {
                    // Win64 variadic calls require FP register args in slots 0..3 to also be
                    // mirrored into the corresponding integer registers (RCX, RDX, R8, R9).
                    static constexpr Reg kWinInt[4] = {kRcx, kRdx, kR8, kR9};
                    for (const auto& leaf : call_plan.leaves) {
                        if (leaf.in_reg && leaf.is_fp && leaf.reg < 4) {
                            assembler_.MovGprXmm(true, kWinInt[leaf.reg], static_cast<Xmm>(leaf.reg));
                        }
                    }
                } else {
                    // SysV variadic calls pass the XMM count in AL.
                    assembler_.MovImm64(kRax, call_plan.xmm_args);
                }
            }
            if (is_indirect) {
                assembler_.CallR(kR11);
            } else {
                assembler_.CallSym(lowering::symbol_of(inst.callee));
            }

            // 5. Store return value into result slot (and always pop any x87 return leaves).
            if (!call_ret_plan.is_void) {
                if (inst.result != 0) {
                    static constexpr Reg kRetInt[3] = {kRax, kRdx, kRcx};
                    static constexpr Xmm kRetFp[2] = {kXmm0, kXmm1};
                    const int32_t base_disp = -function_.vals[inst.result].rbp_off;
                    for (const auto& leaf : call_ret_plan.leaves) {
                        const int32_t d = base_disp + static_cast<int32_t>(leaf.offset);
                        if (leaf.is_fp) {
                            if (leaf.reg_idx < 2) {
                                assembler_.MovfpStore(leaf.type->kind == IrTypeNode::Double, kRbp, d,
                                              kRetFp[leaf.reg_idx]);
                            } else {
                                // reg_idx 2 = ST(0), reg_idx 3 = ST(1); forward iteration pops
                                // ST(0) first, then ST(1).
                                assembler_.X87Fstp(leaf.type->kind == IrTypeNode::Double, kRbp, d);
                            }
                        } else {
                            const Reg r = kRetInt[leaf.reg_idx];
                            if (leaf.type->kind == IrTypeNode::Int && leaf.type->bits == 1) {
                                assembler_.AndR64Imm32(r, 1);
                            }
                            assembler_.StoreMem(ValBytes(leaf.type), kRbp, d, r);
                        }
                    }
                } else {
                    for (const auto& leaf : call_ret_plan.leaves) {
                        if (leaf.is_fp && leaf.reg_idx >= 2) {
                            assembler_.X87FstpSt0();
                        }
                    }
                }
            }
}

}  // namespace crux::x64
