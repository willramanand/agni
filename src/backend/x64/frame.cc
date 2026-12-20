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
#include <unordered_set>

namespace crux::x64 {

using lowering::BinOp;
using lowering::CastOp;
using lowering::IrType;
using lowering::IrTypeNode;
using lowering::Ref;

uint64_t FunctionEncoder::PlanFrame() {
        // 1. Frame layout:
        //    Allocate downward-aligned stack slots for all allocas, Slot SSA values, and any
        //    temporary staging slots needed to break parallel PHI write-before-read hazards.
        //    Win64 saves RBP/RDI/RSI via prologue pushes (preserving 16-byte RBP alignment), so
        //    `frame_cursor` starts at 0 on both Windows and Linux.
        uint64_t frame_cursor = 0;
        auto alloc_slot = [&](uint64_t size, uint64_t align) -> int32_t {
            const uint64_t al = std::max<uint64_t>(8, align);
            if (al > 16) {
                Unsupported("stack slot alignment > 16 -> LLVM fallback");
            }
            const uint64_t sz = std::max<uint64_t>(8, RoundUpU64(size, 8));
            frame_cursor = RoundUpU64(frame_cursor + sz, al);
            if (frame_cursor > (uint64_t{1} << 29U)) {
                Unsupported("stack frame exceeds 512 MiB");
            }
            return static_cast<int32_t>(frame_cursor);
        };

        for (size_t i = 1; i < function_.vals.size(); ++i) {
            auto& v = function_.vals[i];
            if (v.kind == ValKind::kAllocaPtr || v.kind == ValKind::kSlot) {
                const uint64_t sz = environment_.types.alloc_size(v.type);
                const uint64_t al = environment_.types.alignment(v.type);
                v.rbp_off = alloc_slot(sz, al);
            }
        }

        // Pre-allocate staging temp slots for any PHI edge with a write-before-read hazard
        // (e.g., swap cycles `%p1 <- %p2; %p2 <- %p1` or chains `%p1 <- %x; %p2 <- %p1`).
        for (const auto& [edge_key, copies] : function_.phi_copies) {
            if (copies.size() < 2) {
                continue;
            }
            std::unordered_set<uint32_t> written_before;
            std::unordered_set<uint32_t> staged_set;
            std::vector<PhiStage> stages;
            for (const auto& cp : copies) {
                if (IsFnRef(cp.src)) {
                    const uint32_t src_idx = DecodeIdx(cp.src);
                    if (src_idx != cp.dest_val && function_.vals[src_idx].kind == ValKind::kSlot &&
                        written_before.contains(src_idx) && !staged_set.contains(src_idx)) {
                        const int32_t tmp_off =
                            alloc_slot(environment_.types.alloc_size(cp.type), environment_.types.alignment(cp.type));
                        stages.push_back(PhiStage{src_idx, cp.type, tmp_off});
                        staged_set.insert(src_idx);
                    }
                }
                written_before.insert(cp.dest_val);
            }
            if (!stages.empty()) {
                phi_staged_.emplace(edge_key, std::move(stages));
            }
        }

        // Compute maximum outgoing call argument area needed by any call in this function.
        uint32_t max_outgoing = 0;
        bool has_any_call = false;
        bool needs_i128_rt_temps = false;
        for (const auto& blk : function_.blocks) {
            for (const auto& inst : blk.insts) {
                if (inst.kind == InstKind::kCall) {
                    const std::string sym = lowering::symbol_of(inst.callee);
                    if (!sym.starts_with("llvm.")) {
                        has_any_call = true;
                        const auto plan = PlanCallAbi(environment_.types, inst.callee, environment_.is_windows);
                        max_outgoing = std::max(max_outgoing, plan.outgoing_bytes);
                    }
                } else if (inst.kind == InstKind::kCallIndirect) {
                    has_any_call = true;
                    const auto plan = PlanCallAbi(environment_.types, inst.callee, environment_.is_windows);
                    max_outgoing = std::max(max_outgoing, plan.outgoing_bytes);
                } else if (inst.kind == InstKind::kBinary && IsI128(inst.type)) {
                    const auto bop = static_cast<BinOp>(inst.op);
                    if (bop == BinOp::SDiv || bop == BinOp::ExactSDiv || bop == BinOp::UDiv ||
                        bop == BinOp::SRem || bop == BinOp::URem) {
                        has_any_call = true;
                        needs_i128_rt_temps = true;
                    }
                } else if (inst.kind == InstKind::kCast) {
                    const auto cop = static_cast<CastOp>(inst.op);
                    if (((cop == CastOp::SIToFP || cop == CastOp::UIToFP) && IsI128(inst.type2)) ||
                        ((cop == CastOp::FPToSI || cop == CastOp::FPToUI) && IsI128(inst.type))) {
                        has_any_call = true;
                        needs_i128_rt_temps = true;
                    }
                }
            }
        }
        if (needs_i128_rt_temps && environment_.is_windows) {
            i128_tmp_a_ = alloc_slot(16, 16);
            i128_tmp_b_ = alloc_slot(16, 16);
        }
        if (has_any_call && environment_.is_windows) {
            max_outgoing = std::max<uint32_t>(max_outgoing, 32);
        }

        const uint64_t total_frame = RoundUpU64(frame_cursor + max_outgoing, 16);
        if (total_frame > (uint64_t{1} << 29U)) {
            Unsupported("total stack frame too large");
        }
    return total_frame;
}

void FunctionEncoder::EmitPrologue(uint64_t total_frame) {
        // 2. Emit prologue (Win64: 6-byte `push rbp; push rdi; push rsi; mov rbp, rsp` matches
        //    `.xdata` UNWIND_INFO and keeps RBP 16-byte aligned; Linux: `push rbp; mov rbp, rsp`).
        assembler_.Push(kRbp);
        if (environment_.is_windows) {
            assembler_.Push(kRdi);
            assembler_.Push(kRsi);
        }
        assembler_.MovR64R64(kRbp, kRsp);
        if (total_frame >= 4096) {
            if (environment_.is_windows) {
                assembler_.MovImm64(kRax, total_frame);
                assembler_.CallSym("__chkstk");
                assembler_.SubRr(8, kRsp, kRax);
            } else {
                // Inline page-probe loop for Linux (matching LLVM probe-stack=inline-asm).
                const uint32_t probe_loop = assembler_.NewLabel();
                const uint32_t probe_done = assembler_.NewLabel();
                assembler_.MovImm64(kR11, total_frame);
                assembler_.Bind(probe_loop);
                assembler_.CmpR64Imm32(kR11, 4096);
                assembler_.Jcc(kCcB, probe_done);
                assembler_.SubR64Imm32(kRsp, 4096);
                assembler_.OrMem64Imm8(kRsp, 0, 0);
                assembler_.SubR64Imm32(kR11, 4096);
                assembler_.Jmp(probe_loop);
                assembler_.Bind(probe_done);
                assembler_.SubRr(8, kRsp, kR11);
                assembler_.OrMem64Imm8(kRsp, 0, 0);
            }
        } else if (total_frame > 0) {
            assembler_.SubR64Imm32(kRsp, static_cast<int32_t>(total_frame));
        }

        // Spill all incoming parameters into their stack slots!
        const auto in_plan = PlanCallAbi(environment_.types, function_.callee, environment_.is_windows);
        for (const auto& leaf : in_plan.leaves) {
            const uint32_t pval = function_.param_vals[leaf.param_index];
            const int32_t dest_disp =
                -function_.vals[pval].rbp_off + static_cast<int32_t>(leaf.field_offset);
            if (leaf.in_reg) {
                if (leaf.is_fp) {
                    assembler_.MovfpStore(leaf.type->kind == IrTypeNode::Double, kRbp, dest_disp,
                                  static_cast<Xmm>(leaf.reg));
                } else if (leaf.type->kind == IrTypeNode::Int && leaf.type->bits == 1) {
                    assembler_.MovR64R64(kRax, static_cast<Reg>(leaf.reg));
                    assembler_.AndR64Imm32(kRax, 1);
                    assembler_.StoreMem(1, kRbp, dest_disp, kRax);
                } else {
                    assembler_.StoreMem(ValBytes(leaf.type), kRbp, dest_disp, static_cast<Reg>(leaf.reg));
                }
            } else {
                // Win64: [RBP+0]=RSI, +8=RDI, +16=RBP, +24=retaddr, +32..+63=shadow, +64=arg5.
                // SysV:  [RBP+0]=RBP, +8=retaddr, +16=stack arg0.
                const int32_t caller_disp = (environment_.is_windows ? 64 : 16) + leaf.stack_slot * 8;
                if (leaf.is_fp) {
                    assembler_.MovfpLoad(leaf.type->kind == IrTypeNode::Double, kXmm0, kRbp, caller_disp);
                    assembler_.MovfpStore(leaf.type->kind == IrTypeNode::Double, kRbp, dest_disp, kXmm0);
                } else {
                    assembler_.LoadMem(ValBytes(leaf.type), kRax, kRbp, caller_disp);
                    if (leaf.type->kind == IrTypeNode::Int && leaf.type->bits == 1) {
                        assembler_.AndR64Imm32(kRax, 1);
                    }
                    assembler_.StoreMem(ValBytes(leaf.type), kRbp, dest_disp, kRax);
                }
            }
        }

        // Emit entry-block frame_stores
        for (size_t i = 0; i < function_.frame_stores.size(); ++i) {
            const Ref val = function_.frame_stores[i].first;
            const Ref dest = function_.frame_stores[i].second;
            const IrType st_ty = function_.frame_store_types[i];
            LoadScalarGpr(dest, environment_.types.ptr(), kR9);
            StoreValToMem(val, st_ty, kR9, 0);
        }
}

}  // namespace crux::x64
