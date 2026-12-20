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

using lowering::Attribute;
using lowering::IrType;
using lowering::IrTypeNode;

// Helper to emit parallel-safe PHI copies for edge (pred -> succ).
void FunctionEncoder::CopyRbpSlot(int32_t dst_off, int32_t src_off, IrType t) {
            if (dst_off == src_off) {
                return;
            }
            if (IsFpType(t)) {
                const bool is_f64 = t->kind == IrTypeNode::Double;
                assembler_.MovfpLoad(is_f64, kXmm0, kRbp, -src_off);
                assembler_.MovfpStore(is_f64, kRbp, -dst_off, kXmm0);
            } else if (IsI128(t)) {
                assembler_.LoadMem(8, kRax, kRbp, -src_off);
                assembler_.LoadMem(8, kRdx, kRbp, -src_off + 8);
                assembler_.StoreMem(8, kRbp, -dst_off, kRax);
                assembler_.StoreMem(8, kRbp, -dst_off + 8, kRdx);
            } else if (IsScalarType(t)) {
                const unsigned b = ValBytes(t);
                assembler_.LoadMem(b, kRax, kRbp, -src_off);
                assembler_.StoreMem(b, kRbp, -dst_off, kRax);
            } else {
                const uint64_t sz = environment_.types.alloc_size(t);
                if (sz > 0) {
                    assembler_.LeaMem(kR10, kRbp, -dst_off);
                    assembler_.LeaMem(kR11, kRbp, -src_off);
                    EmitCopyBytes(kR10, kR11, sz);
                }
            }
}

void FunctionEncoder::EmitPhiCopies(uint32_t pred, uint32_t succ) {
            const uint64_t key = (static_cast<uint64_t>(pred) << 32U) | succ;
            const auto it = function_.phi_copies.find(key);
            if (it == function_.phi_copies.end()) {
                return;
            }
            const auto staged_it = phi_staged_.find(key);
            if (staged_it != phi_staged_.end()) {
                // Phase 1: snapshot every conflicting source slot into its dedicated temp slot.
                for (const auto& st : staged_it->second) {
                    CopyRbpSlot(st.tmp_rbp_off, function_.vals[st.src_val].rbp_off, st.type);
                }
            }
            // Phase 2: write all PHI destinations, reading staged sources from their temp slots.
            for (const auto& cp : it->second) {
                if (IsFnRef(cp.src)) {
                    const uint32_t src_idx = DecodeIdx(cp.src);
                    if (src_idx == cp.dest_val) {
                        continue; // self-copy no-op
                    }
                    if (staged_it != phi_staged_.end()) {
                        int32_t staged_off = 0;
                        for (const auto& st : staged_it->second) {
                            if (st.src_val == src_idx) {
                                staged_off = st.tmp_rbp_off;
                                break;
                            }
                        }
                        if (staged_off != 0) {
                            CopyRbpSlot(function_.vals[cp.dest_val].rbp_off, staged_off, cp.type);
                            continue;
                        }
                    }
                }
                StoreValToMem(cp.src, cp.type, kRbp, -function_.vals[cp.dest_val].rbp_off);
            }
}

bool FunctionEncoder::HasPhiCopies(uint32_t pred, uint32_t succ) {
            const uint64_t key = (static_cast<uint64_t>(pred) << 32U) | succ;
            return function_.phi_copies.contains(key);
}

void FunctionEncoder::EmitSwitch(const FastInst& inst, uint32_t bi) {
                    if (IsI128(inst.type)) {
                        LoadI128(inst.a, kR8, kR9);
                        for (const auto& [case_ref, target_blk] : inst.switch_cases) {
                            LoadI128(case_ref, kRax, kRdx);
                            assembler_.XorRr(8, kRax, kR8);
                            assembler_.XorRr(8, kRdx, kR9);
                            assembler_.OrRr(8, kRax, kRdx);
                            if (!HasPhiCopies(bi, target_blk)) {
                                assembler_.Jcc(kCcE, block_labels_[target_blk]);
                            } else {
                                const uint32_t next_cmp = assembler_.NewLabel();
                                assembler_.Jcc(kCcNe, next_cmp);
                                EmitPhiCopies(bi, target_blk);
                                assembler_.Jmp(block_labels_[target_blk]);
                                assembler_.Bind(next_cmp);
                            }
                        }
                        EmitPhiCopies(bi, inst.target1);
                        assembler_.Jmp(block_labels_[inst.target1]);
                        return;
                    }
                    const unsigned b = ValBytes(inst.type);
                    const bool is_i1 = inst.type->kind == IrTypeNode::Int && inst.type->bits == 1;
                    LoadScalarGpr(inst.a, inst.type, kRax);
                    if (is_i1) {
                        assembler_.AndR64Imm32(kRax, 1);
                    }
                    for (const auto& [case_ref, target_blk] : inst.switch_cases) {
                        LoadScalarGpr(case_ref, inst.type, kRcx);
                        if (is_i1) {
                            assembler_.AndR64Imm32(kRcx, 1);
                        }
                        assembler_.CmpRr(b, kRax, kRcx);
                        if (!HasPhiCopies(bi, target_blk)) {
                            assembler_.Jcc(kCcE, block_labels_[target_blk]);
                        } else {
                            const uint32_t next_cmp = assembler_.NewLabel();
                            assembler_.Jcc(kCcNe, next_cmp);
                            EmitPhiCopies(bi, target_blk);
                            assembler_.Jmp(block_labels_[target_blk]);
                            assembler_.Bind(next_cmp);
                        }
                    }
                    EmitPhiCopies(bi, inst.target1);
                    assembler_.Jmp(block_labels_[inst.target1]);
}

void FunctionEncoder::EmitRet(const FastInst& inst) {
                    if (!return_plan_.is_void) {
                        static constexpr Reg kRetInt[3] = {kRax, kRdx, kRcx};
                        static constexpr Xmm kRetFp[2] = {kXmm0, kXmm1};
                        if (!return_plan_.is_struct && IsI128(function_.callee.result)) {
                            LoadI128(inst.a, kRax, kRdx);
                        } else if (!return_plan_.is_struct) {
                            const auto& leaf = return_plan_.leaves[0];
                            if (leaf.is_fp) {
                                LoadFpXmm(inst.a, leaf.type->kind == IrTypeNode::Double, kXmm0,
                                            kRax);
                            } else {
                                LoadScalarGpr(inst.a, leaf.type, kRax);
                                bool zext =
                                    (leaf.type->kind == IrTypeNode::Int && leaf.type->bits == 1);
                                bool sext = false;
                                for (const auto k : function_.callee.result_attributes.kinds) {
                                    if (k == Attribute::ZeroExt) {
                                        zext = true;
                                    }
                                    if (k == Attribute::SignExt) {
                                        sext = true;
                                    }
                                }
                                if (zext) {
                                    if (leaf.type->bits == 1) {
                                        assembler_.AndR64Imm32(kRax, 1);
                                    } else if (leaf.type->bits == 8) {
                                        assembler_.MovzxR64R8(kRax, kRax);
                                    } else if (leaf.type->bits == 16) {
                                        assembler_.MovzxR64R16(kRax, kRax);
                                    }
                                } else if (sext) {
                                    if (leaf.type->bits == 8) {
                                        assembler_.MovsxR64R8(kRax, kRax);
                                    } else if (leaf.type->bits == 16) {
                                        assembler_.MovsxR64R16(kRax, kRax);
                                    }
                                }
                            }
                        } else {
                            const auto& fv = function_.vals[DecodeIdx(inst.a)];
                            for (const auto& leaf : return_plan_.leaves) {
                                const int32_t d = -fv.rbp_off + static_cast<int32_t>(leaf.offset);
                                if (leaf.is_fp) {
                                    if (leaf.reg_idx < 2) {
                                        if (fv.kind == ValKind::kPoison) {
                                            assembler_.XorR32R32(kR10, kR10);
                                            assembler_.MovXmmGpr(leaf.type->kind == IrTypeNode::Double,
                                                          kRetFp[leaf.reg_idx], kR10);
                                        } else {
                                            assembler_.MovfpLoad(leaf.type->kind == IrTypeNode::Double,
                                                         kRetFp[leaf.reg_idx], kRbp, d);
                                        }
                                    }
                                } else {
                                    const Reg dst = kRetInt[leaf.reg_idx];
                                    if (fv.kind == ValKind::kPoison) {
                                        assembler_.XorR32R32(dst, dst);
                                    } else {
                                        assembler_.LoadMem(ValBytes(leaf.type), dst, kRbp, d);
                                        if (leaf.type->kind == IrTypeNode::Int &&
                                            leaf.type->bits == 1) {
                                            assembler_.AndR64Imm32(dst, 1);
                                        }
                                    }
                                }
                            }
                            // Push x87 return leaves in reverse order (reg_idx 3 -> ST(1),
                            // then reg_idx 2 -> ST(0)) to match LLVM RetCC_X86_64_C.
                            for (auto it = return_plan_.leaves.rbegin(); it != return_plan_.leaves.rend();
                                 ++it) {
                                if (it->is_fp && it->reg_idx >= 2) {
                                    if (fv.kind == ValKind::kPoison) {
                                        assembler_.X87Fldz();
                                    } else {
                                        const int32_t d =
                                            -fv.rbp_off + static_cast<int32_t>(it->offset);
                                        assembler_.X87Fld(it->type->kind == IrTypeNode::Double, kRbp, d);
                                    }
                                }
                            }
                        }
                    }
                    assembler_.Jmp(epilogue_label_);
}

}  // namespace crux::x64
