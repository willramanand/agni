#include "backend/x64/sink.h"
#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>
#include "backend/x64/object.h"
#include "backend/x64/unsupported.h"
#include "lowering/builder.hpp"
#include "backend/x64/abi.h"
#include "backend/x64/bytes.h"
#include "backend/x64/function_ir.h"
#include "backend/x64/value_types.h"
#include <algorithm>
#include <limits>
#include <optional>
#include <string_view>
#include <iterator>
#include "lowering/sink.hpp"
#include "backend/x64/assembler.h"
#include "backend/x64/registers.h"
#include <map>
#include <unordered_set>
#include <unordered_map>
#include <cmath>
#include <cassert>

namespace crux::x64 {

using lowering::AtomicOrder;
using lowering::AtomicRmw;
using lowering::Attribute;
using lowering::BinOp;
using lowering::CastOp;
using lowering::FPred;
using lowering::IrType;
using lowering::IrTypeNode;
using lowering::Pred;
using lowering::Ref;

void FastX64Sink::EmitFunction(FastFunc& fn) {
        X64Asm a;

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

        for (size_t i = 1; i < fn.vals.size(); ++i) {
            auto& v = fn.vals[i];
            if (v.kind == ValKind::kAllocaPtr || v.kind == ValKind::kSlot) {
                const uint64_t sz = types_.alloc_size(v.type);
                const uint64_t al = types_.alignment(v.type);
                v.rbp_off = alloc_slot(sz, al);
            }
        }

        // Pre-allocate staging temp slots for any PHI edge with a write-before-read hazard
        // (e.g., swap cycles `%p1 <- %p2; %p2 <- %p1` or chains `%p1 <- %x; %p2 <- %p1`).
        struct PhiStage {
            uint32_t src_val = 0;
            IrType type{};
            int32_t tmp_rbp_off = 0;
        };
        std::unordered_map<uint64_t, std::vector<PhiStage>> phi_staged;
        for (const auto& [edge_key, copies] : fn.phi_copies) {
            if (copies.size() < 2) {
                continue;
            }
            std::unordered_set<uint32_t> written_before;
            std::unordered_set<uint32_t> staged_set;
            std::vector<PhiStage> stages;
            for (const auto& cp : copies) {
                if (IsFnRef(cp.src)) {
                    const uint32_t src_idx = DecodeIdx(cp.src);
                    if (src_idx != cp.dest_val && fn.vals[src_idx].kind == ValKind::kSlot &&
                        written_before.contains(src_idx) && !staged_set.contains(src_idx)) {
                        const int32_t tmp_off =
                            alloc_slot(types_.alloc_size(cp.type), types_.alignment(cp.type));
                        stages.push_back(PhiStage{src_idx, cp.type, tmp_off});
                        staged_set.insert(src_idx);
                    }
                }
                written_before.insert(cp.dest_val);
            }
            if (!stages.empty()) {
                phi_staged.emplace(edge_key, std::move(stages));
            }
        }

        // Compute maximum outgoing call argument area needed by any call in this function.
        uint32_t max_outgoing = 0;
        bool has_any_call = false;
        bool needs_i128_rt_temps = false;
        for (const auto& blk : fn.blocks) {
            for (const auto& inst : blk.insts) {
                if (inst.kind == InstKind::kCall) {
                    const std::string sym = lowering::symbol_of(inst.callee);
                    if (!sym.starts_with("llvm.")) {
                        has_any_call = true;
                        const auto plan = PlanCallAbi(types_, inst.callee, is_windows_);
                        max_outgoing = std::max(max_outgoing, plan.outgoing_bytes);
                    }
                } else if (inst.kind == InstKind::kCallIndirect) {
                    has_any_call = true;
                    const auto plan = PlanCallAbi(types_, inst.callee, is_windows_);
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
        int32_t i128_tmp_a = 0;
        int32_t i128_tmp_b = 0;
        if (needs_i128_rt_temps && is_windows_) {
            i128_tmp_a = alloc_slot(16, 16);
            i128_tmp_b = alloc_slot(16, 16);
        }
        if (has_any_call && is_windows_) {
            max_outgoing = std::max<uint32_t>(max_outgoing, 32);
        }

        const uint64_t total_frame = RoundUpU64(frame_cursor + max_outgoing, 16);
        if (total_frame > (uint64_t{1} << 29U)) {
            Unsupported("total stack frame too large");
        }

        // Helper lambdas for loading/storing SSA values in this function
        auto val_bytes = [&](IrType t) -> unsigned {
            if (t->kind == IrTypeNode::Ptr) {
                return 8;
            }
            if (t->kind == IrTypeNode::Float) {
                return 4;
            }
            if (t->kind == IrTypeNode::Double) {
                return 8;
            }
            if (t->kind == IrTypeNode::Int) {
                if (t->bits == 128) {
                    Unsupported("val_bytes called on i128");
                }
                return t->bits <= 8 ? 1U : t->bits <= 16 ? 2U : t->bits <= 32 ? 4U : 8U;
            }
            Unsupported("non-scalar val_bytes");
        };

        auto load_i128 = [&](Ref r, Reg dst_lo, Reg dst_hi) {
            if (!IsFnRef(r)) {
                Unsupported("unexpected non-fn ref for i128");
            }
            const auto& fv = fn.vals[DecodeIdx(r)];
            if (fv.kind == ValKind::kImmInt) {
                a.MovImm64(dst_lo, fv.imm);
                a.MovImm64(dst_hi, fv.imm_hi);
                return;
            }
            if (fv.kind == ValKind::kPoison) {
                a.XorR32R32(dst_lo, dst_lo);
                a.XorR32R32(dst_hi, dst_hi);
                return;
            }
            if (fv.kind == ValKind::kSlot) {
                a.LoadMem(8, dst_lo, kRbp, -fv.rbp_off);
                a.LoadMem(8, dst_hi, kRbp, -fv.rbp_off + 8);
                return;
            }
            Unsupported("unexpected ValKind for i128");
        };

        auto store_slot_i128 = [&](uint32_t v_idx, Reg src_lo, Reg src_hi) {
            const auto& fv = fn.vals[v_idx];
            a.StoreMem(8, kRbp, -fv.rbp_off, src_lo);
            a.StoreMem(8, kRbp, -fv.rbp_off + 8, src_hi);
        };

        auto emit_sym_addr = [&](Reg dst, const std::string& sym, int64_t addend) {
            if (!is_windows_ && !dso_local_syms_.contains(sym)) {
                a.MovGotSym(dst, sym, addend);
            } else {
                a.LeaRipSym(dst, sym, addend);
            }
        };

        auto load_scalar_gpr = [&](Ref r, IrType t, Reg dst) {
            if (t->kind == IrTypeNode::Int && t->bits > 64) {
                Unsupported("integer width > 64 in load_scalar_gpr");
            }
            if (IsModRef(r)) {
                const auto& mv = mod_vals_[DecodeIdx(r)];
                if (mv.kind == ModVal::kNullPtr) {
                    a.XorR32R32(dst, dst);
                } else {
                    emit_sym_addr(dst, mv.symbol, 0);
                }
                return;
            }
            const auto& fv = fn.vals[DecodeIdx(r)];
            switch (fv.kind) {
            case ValKind::kImmInt:
                a.MovImm64(dst, fv.imm);
                return;
            case ValKind::kPoison:
                a.XorR32R32(dst, dst);
                return;
            case ValKind::kAllocaPtr:
                a.LeaMem(dst, kRbp, -fv.rbp_off);
                return;
            case ValKind::kGlobalAddr:
                emit_sym_addr(dst, fv.sym, fv.addend);
                return;
            case ValKind::kSlot:
                a.LoadMem(val_bytes(t), dst, kRbp, -fv.rbp_off);
                return;
            case ValKind::kImmFloat:
                a.MovImm64(dst, fv.imm);
                return;
            }
        };

        auto load_fp_xmm = [&](Ref r, bool is_f64, Xmm dst, Reg scratch_gpr) {
            if (IsFnRef(r)) {
                const auto& fv = fn.vals[DecodeIdx(r)];
                if (fv.kind == ValKind::kImmFloat) {
                    a.MovImm64(scratch_gpr, fv.imm);
                    a.MovXmmGpr(is_f64, dst, scratch_gpr);
                    return;
                }
                if (fv.kind == ValKind::kPoison) {
                    a.XorR32R32(scratch_gpr, scratch_gpr);
                    a.MovXmmGpr(is_f64, dst, scratch_gpr);
                    return;
                }
                if (fv.kind == ValKind::kSlot) {
                    a.MovfpLoad(is_f64, dst, kRbp, -fv.rbp_off);
                    return;
                }
            }
            Unsupported("unexpected fp operand kind");
        };

        auto store_slot_gpr = [&](uint32_t v_idx, IrType t, Reg src) {
            const auto& fv = fn.vals[v_idx];
            a.StoreMem(val_bytes(t), kRbp, -fv.rbp_off, src);
        };

        auto store_slot_fp = [&](uint32_t v_idx, bool is_f64, Xmm src) {
            const auto& fv = fn.vals[v_idx];
            a.MovfpStore(is_f64, kRbp, -fv.rbp_off, src);
        };

        // Copy `n` bytes from [src_ptr] to [dst_ptr] (clobbers RDI, RSI, RCX, RAX).
        auto emit_copy_bytes = [&](Reg dst_ptr, Reg src_ptr, uint64_t n) {
            if (n == 0) {
                return;
            }
            if (n <= 64) {
                uint64_t off = 0;
                while (off + 8 <= n) {
                    a.LoadMem(8, kRax, src_ptr, static_cast<int32_t>(off));
                    a.StoreMem(8, dst_ptr, static_cast<int32_t>(off), kRax);
                    off += 8;
                }
                if (off + 4 <= n) {
                    a.LoadMem(4, kRax, src_ptr, static_cast<int32_t>(off));
                    a.StoreMem(4, dst_ptr, static_cast<int32_t>(off), kRax);
                    off += 4;
                }
                if (off + 2 <= n) {
                    a.LoadMem(2, kRax, src_ptr, static_cast<int32_t>(off));
                    a.StoreMem(2, dst_ptr, static_cast<int32_t>(off), kRax);
                    off += 2;
                }
                if (off + 1 <= n) {
                    a.LoadMem(1, kRax, src_ptr, static_cast<int32_t>(off));
                    a.StoreMem(1, dst_ptr, static_cast<int32_t>(off), kRax);
                }
                return;
            }
            if (dst_ptr == kRsi && src_ptr == kRdi) {
                a.MovR64R64(kR10, src_ptr);
                a.MovR64R64(kRdi, dst_ptr);
                a.MovR64R64(kRsi, kR10);
            } else if (dst_ptr == kRsi) {
                a.MovR64R64(kRdi, dst_ptr);
                a.MovR64R64(kRsi, src_ptr);
            } else {
                a.MovR64R64(kRsi, src_ptr);
                a.MovR64R64(kRdi, dst_ptr);
            }
            a.MovImm64(kRcx, n);
            a.Cld();
            a.RepMovsb();
        };

        // Zero `n` bytes at [dst_ptr] (clobbers RDI, RCX, RAX).
        auto emit_zero_bytes = [&](Reg dst_ptr, uint64_t n) {
            if (n == 0) {
                return;
            }
            a.XorR32R32(kRax, kRax);
            if (n <= 64) {
                uint64_t off = 0;
                while (off + 8 <= n) {
                    a.StoreMem(8, dst_ptr, static_cast<int32_t>(off), kRax);
                    off += 8;
                }
                if (off + 4 <= n) {
                    a.StoreMem(4, dst_ptr, static_cast<int32_t>(off), kRax);
                    off += 4;
                }
                if (off + 2 <= n) {
                    a.StoreMem(2, dst_ptr, static_cast<int32_t>(off), kRax);
                    off += 2;
                }
                if (off + 1 <= n) {
                    a.StoreMem(1, dst_ptr, static_cast<int32_t>(off), kRax);
                }
                return;
            }
            a.MovR64R64(kRdi, dst_ptr);
            a.MovImm64(kRcx, n);
            a.Cld();
            a.RepStosb();
        };

        // Copy arbitrary value `src` of type `t` into memory at `[dst_base + dst_disp]`.
        auto store_val_to_mem = [&](Ref src, IrType t, Reg dst_base, int32_t dst_disp) {
            if (IsFpType(t)) {
                load_fp_xmm(src, t->kind == IrTypeNode::Double, kXmm0, kRax);
                a.MovfpStore(t->kind == IrTypeNode::Double, dst_base, dst_disp, kXmm0);
                return;
            }
            if (IsI128(t)) {
                load_i128(src, kRax, kRdx);
                a.StoreMem(8, dst_base, dst_disp, kRax);
                a.StoreMem(8, dst_base, dst_disp + 8, kRdx);
                return;
            }
            if (IsScalarType(t)) {
                load_scalar_gpr(src, t, kRax);
                a.StoreMem(val_bytes(t), dst_base, dst_disp, kRax);
                return;
            }
            const uint64_t sz = types_.alloc_size(t);
            if (sz == 0) {
                return;
            }
            if (IsFnRef(src) && fn.vals[DecodeIdx(src)].kind == ValKind::kPoison) {
                a.LeaMem(kR10, dst_base, dst_disp);
                emit_zero_bytes(kR10, sz);
                return;
            }
            if (!IsFnRef(src) || fn.vals[DecodeIdx(src)].kind != ValKind::kSlot) {
                Unsupported("unsupported aggregate source ref");
            }
            const int32_t src_off = fn.vals[DecodeIdx(src)].rbp_off;
            a.LeaMem(kR10, dst_base, dst_disp);
            a.LeaMem(kR11, kRbp, -src_off);
            emit_copy_bytes(kR10, kR11, sz);
        };

        // 2. Emit prologue (Win64: 6-byte `push rbp; push rdi; push rsi; mov rbp, rsp` matches
        //    `.xdata` UNWIND_INFO and keeps RBP 16-byte aligned; Linux: `push rbp; mov rbp, rsp`).
        a.Push(kRbp);
        if (is_windows_) {
            a.Push(kRdi);
            a.Push(kRsi);
        }
        a.MovR64R64(kRbp, kRsp);
        if (total_frame >= 4096) {
            if (is_windows_) {
                a.MovImm64(kRax, total_frame);
                a.CallSym("__chkstk");
                a.SubRr(8, kRsp, kRax);
            } else {
                // Inline page-probe loop for Linux (matching LLVM probe-stack=inline-asm).
                const uint32_t probe_loop = a.NewLabel();
                const uint32_t probe_done = a.NewLabel();
                a.MovImm64(kR11, total_frame);
                a.Bind(probe_loop);
                a.CmpR64Imm32(kR11, 4096);
                a.Jcc(kCcB, probe_done);
                a.SubR64Imm32(kRsp, 4096);
                a.OrMem64Imm8(kRsp, 0, 0);
                a.SubR64Imm32(kR11, 4096);
                a.Jmp(probe_loop);
                a.Bind(probe_done);
                a.SubRr(8, kRsp, kR11);
                a.OrMem64Imm8(kRsp, 0, 0);
            }
        } else if (total_frame > 0) {
            a.SubR64Imm32(kRsp, static_cast<int32_t>(total_frame));
        }

        // Spill all incoming parameters into their stack slots!
        const auto in_plan = PlanCallAbi(types_, fn.callee, is_windows_);
        for (const auto& leaf : in_plan.leaves) {
            const uint32_t pval = fn.param_vals[leaf.param_index];
            const int32_t dest_disp =
                -fn.vals[pval].rbp_off + static_cast<int32_t>(leaf.field_offset);
            if (leaf.in_reg) {
                if (leaf.is_fp) {
                    a.MovfpStore(leaf.type->kind == IrTypeNode::Double, kRbp, dest_disp,
                                  static_cast<Xmm>(leaf.reg));
                } else if (leaf.type->kind == IrTypeNode::Int && leaf.type->bits == 1) {
                    a.MovR64R64(kRax, static_cast<Reg>(leaf.reg));
                    a.AndR64Imm32(kRax, 1);
                    a.StoreMem(1, kRbp, dest_disp, kRax);
                } else {
                    a.StoreMem(val_bytes(leaf.type), kRbp, dest_disp, static_cast<Reg>(leaf.reg));
                }
            } else {
                // Win64: [RBP+0]=RSI, +8=RDI, +16=RBP, +24=retaddr, +32..+63=shadow, +64=arg5.
                // SysV:  [RBP+0]=RBP, +8=retaddr, +16=stack arg0.
                const int32_t caller_disp = (is_windows_ ? 64 : 16) + leaf.stack_slot * 8;
                if (leaf.is_fp) {
                    a.MovfpLoad(leaf.type->kind == IrTypeNode::Double, kXmm0, kRbp, caller_disp);
                    a.MovfpStore(leaf.type->kind == IrTypeNode::Double, kRbp, dest_disp, kXmm0);
                } else {
                    a.LoadMem(val_bytes(leaf.type), kRax, kRbp, caller_disp);
                    if (leaf.type->kind == IrTypeNode::Int && leaf.type->bits == 1) {
                        a.AndR64Imm32(kRax, 1);
                    }
                    a.StoreMem(val_bytes(leaf.type), kRbp, dest_disp, kRax);
                }
            }
        }

        // Emit entry-block frame_stores
        for (size_t i = 0; i < fn.frame_stores.size(); ++i) {
            const Ref val = fn.frame_stores[i].first;
            const Ref dest = fn.frame_stores[i].second;
            const IrType st_ty = fn.frame_store_types[i];
            load_scalar_gpr(dest, types_.ptr(), kR9);
            store_val_to_mem(val, st_ty, kR9, 0);
        }

        // Allocate assembler labels for every basic block
        std::vector<uint32_t> blk_labels(fn.blocks.size());
        for (size_t b = 0; b < fn.blocks.size(); ++b) {
            blk_labels[b] = a.NewLabel();
        }

        const uint32_t epilogue_label = a.NewLabel();
        const auto ret_plan = PlanReturnAbi(types_, fn.callee);

        // Helper to emit parallel-safe PHI copies for edge (pred -> succ).
        auto copy_rbp_slot = [&](int32_t dst_off, int32_t src_off, IrType t) {
            if (dst_off == src_off) {
                return;
            }
            if (IsFpType(t)) {
                const bool is_f64 = t->kind == IrTypeNode::Double;
                a.MovfpLoad(is_f64, kXmm0, kRbp, -src_off);
                a.MovfpStore(is_f64, kRbp, -dst_off, kXmm0);
            } else if (IsI128(t)) {
                a.LoadMem(8, kRax, kRbp, -src_off);
                a.LoadMem(8, kRdx, kRbp, -src_off + 8);
                a.StoreMem(8, kRbp, -dst_off, kRax);
                a.StoreMem(8, kRbp, -dst_off + 8, kRdx);
            } else if (IsScalarType(t)) {
                const unsigned b = val_bytes(t);
                a.LoadMem(b, kRax, kRbp, -src_off);
                a.StoreMem(b, kRbp, -dst_off, kRax);
            } else {
                const uint64_t sz = types_.alloc_size(t);
                if (sz > 0) {
                    a.LeaMem(kR10, kRbp, -dst_off);
                    a.LeaMem(kR11, kRbp, -src_off);
                    emit_copy_bytes(kR10, kR11, sz);
                }
            }
        };
        auto emit_phi_copies = [&](uint32_t pred, uint32_t succ) {
            const uint64_t key = (static_cast<uint64_t>(pred) << 32U) | succ;
            const auto it = fn.phi_copies.find(key);
            if (it == fn.phi_copies.end()) {
                return;
            }
            const auto staged_it = phi_staged.find(key);
            if (staged_it != phi_staged.end()) {
                // Phase 1: snapshot every conflicting source slot into its dedicated temp slot.
                for (const auto& st : staged_it->second) {
                    copy_rbp_slot(st.tmp_rbp_off, fn.vals[st.src_val].rbp_off, st.type);
                }
            }
            // Phase 2: write all PHI destinations, reading staged sources from their temp slots.
            for (const auto& cp : it->second) {
                if (IsFnRef(cp.src)) {
                    const uint32_t src_idx = DecodeIdx(cp.src);
                    if (src_idx == cp.dest_val) {
                        continue; // self-copy no-op
                    }
                    if (staged_it != phi_staged.end()) {
                        int32_t staged_off = 0;
                        for (const auto& st : staged_it->second) {
                            if (st.src_val == src_idx) {
                                staged_off = st.tmp_rbp_off;
                                break;
                            }
                        }
                        if (staged_off != 0) {
                            copy_rbp_slot(fn.vals[cp.dest_val].rbp_off, staged_off, cp.type);
                            continue;
                        }
                    }
                }
                store_val_to_mem(cp.src, cp.type, kRbp, -fn.vals[cp.dest_val].rbp_off);
            }
        };
        auto has_phi_copies = [&](uint32_t pred, uint32_t succ) -> bool {
            const uint64_t key = (static_cast<uint64_t>(pred) << 32U) | succ;
            return fn.phi_copies.contains(key);
        };

        // Helper to emit an intrinsic call
        auto emit_intrinsic = [&](const FastInst& inst) {
            const std::string sym = lowering::symbol_of(inst.callee);
            if (sym == "llvm.memcpy.p0.p0.i64") {
                load_scalar_gpr(inst.args[0], types_.ptr(), kRdi);
                load_scalar_gpr(inst.args[1], types_.ptr(), kRsi);
                load_scalar_gpr(inst.args[2], types_.i64(), kRcx);
                a.Cld();
                a.RepMovsb();
                return;
            }
            if (sym == "llvm.memset.p0.i64") {
                load_scalar_gpr(inst.args[0], types_.ptr(), kRdi);
                load_scalar_gpr(inst.args[1], types_.i8(), kRax);
                load_scalar_gpr(inst.args[2], types_.i64(), kRcx);
                a.Cld();
                a.RepStosb();
                return;
            }
            if (sym == "llvm.memmove.p0.p0.i64") {
                load_scalar_gpr(inst.args[0], types_.ptr(), kRdi);
                load_scalar_gpr(inst.args[1], types_.ptr(), kRsi);
                load_scalar_gpr(inst.args[2], types_.i64(), kRcx);
                const uint32_t fwd = a.NewLabel();
                const uint32_t done = a.NewLabel();
                a.TestRr(8, kRcx, kRcx);
                a.Jcc(kCcE, done);
                a.CmpRr(8, kRdi, kRsi);
                a.Jcc(kCcBe, fwd);
                // backward copy: rdi += rcx - 1; rsi += rcx - 1; std; rep movsb; cld
                a.AddRr(8, kRdi, kRcx);
                a.SubR64Imm32(kRdi, 1);
                a.AddRr(8, kRsi, kRcx);
                a.SubR64Imm32(kRsi, 1);
                a.Std();
                a.RepMovsb();
                a.Cld();
                a.Jmp(done);
                a.Bind(fwd);
                a.Cld();
                a.RepMovsb();
                a.Bind(done);
                return;
            }
            if (sym == "llvm.x86.sse2.pause") {
                a.Pause();
                return;
            }
            if (IsSupportedOverflowIntrinsic(sym)) {
                const IrType elem_ty = inst.callee.params[0];
                const int32_t dst_off = fn.vals[inst.result].rbp_off;
                const uint64_t ov_off = PhysicalFieldOffset(types_, inst.type, 1);
                if (IsI128(elem_ty)) {
                    if (sym.starts_with("llvm.sadd.") || sym.starts_with("llvm.uadd.")) {
                        const bool is_signed = sym.starts_with("llvm.sadd.");
                        load_i128(inst.args[0], kRax, kRdx);
                        load_i128(inst.args[1], kRcx, kR8);
                        a.AddRr(8, kRax, kRcx);
                        a.AdcR64R64(kRdx, kR8);
                        a.Setcc(is_signed ? kCcO : kCcB, kR9);
                        a.StoreMem(8, kRbp, -dst_off, kRax);
                        a.StoreMem(8, kRbp, -dst_off + 8, kRdx);
                        a.StoreMem(1, kRbp, -dst_off + static_cast<int32_t>(ov_off), kR9);
                        return;
                    }
                    if (sym.starts_with("llvm.ssub.") || sym.starts_with("llvm.usub.")) {
                        const bool is_signed = sym.starts_with("llvm.ssub.");
                        load_i128(inst.args[0], kRax, kRdx);
                        load_i128(inst.args[1], kRcx, kR8);
                        a.SubRr(8, kRax, kRcx);
                        a.SbbR64R64(kRdx, kR8);
                        a.Setcc(is_signed ? kCcO : kCcB, kR9);
                        a.StoreMem(8, kRbp, -dst_off, kRax);
                        a.StoreMem(8, kRbp, -dst_off + 8, kRdx);
                        a.StoreMem(1, kRbp, -dst_off + static_cast<int32_t>(ov_off), kR9);
                        return;
                    }
                    if (sym.starts_with("llvm.umul.") || sym.starts_with("llvm.smul.")) {
                        const bool is_signed = sym.starts_with("llvm.smul.");
                        load_i128(inst.args[0], kR8, kR9);   // a_lo, a_hi
                        load_i128(inst.args[1], kR10, kR11); // b_lo, b_hi
                        if (is_signed) {
                            // Save neg_res = (a_hi ^ b_hi) < 0 in dst ov byte temporarily.
                            a.MovR64R64(kRax, kR9);
                            a.XorRr(8, kRax, kR11);
                            a.TestRr(8, kRax, kRax);
                            a.Setcc(kCcS, kRax);
                            a.StoreMem(1, kRbp, -dst_off + static_cast<int32_t>(ov_off), kRax);
                            // |a|
                            const uint32_t a_pos = a.NewLabel();
                            a.TestRr(8, kR9, kR9);
                            a.Jcc(kCcNs, a_pos);
                            a.XorR32R32(kRax, kRax);
                            a.NotR(8, kR8);
                            a.NotR(8, kR9);
                            a.AddR64Imm32(kR8, 1);
                            a.AdcR64R64(kR9, kRax);
                            a.Bind(a_pos);
                            // |b|
                            const uint32_t b_pos = a.NewLabel();
                            a.TestRr(8, kR11, kR11);
                            a.Jcc(kCcNs, b_pos);
                            a.XorR32R32(kRax, kRax);
                            a.NotR(8, kR10);
                            a.NotR(8, kR11);
                            a.AddR64Imm32(kR10, 1);
                            a.AdcR64R64(kR11, kRax);
                            a.Bind(b_pos);
                        }
                        // Unsigned 128x128 -> (RAX = u_lo, RDX = u_hi), RDI = uov
                        a.TestRr(8, kR9, kR9);
                        a.Setcc(kCcNe, kRdi);
                        a.TestRr(8, kR11, kR11);
                        a.Setcc(kCcNe, kRsi);
                        a.AndRr(1, kRdi, kRsi);
                        // a_hi * b_lo
                        a.MovR64R64(kRax, kR9);
                        a.MulR(8, kR10);
                        a.Setcc(kCcB, kRsi);
                        a.OrRr(1, kRdi, kRsi);
                        a.MovR64R64(kRcx, kRax);
                        // a_lo * b_hi
                        a.MovR64R64(kRax, kR8);
                        a.MulR(8, kR11);
                        a.Setcc(kCcB, kRsi);
                        a.OrRr(1, kRdi, kRsi);
                        a.AddRr(8, kRcx, kRax);
                        a.Setcc(kCcB, kRsi);
                        a.OrRr(1, kRdi, kRsi);
                        // a_lo * b_lo
                        a.MovR64R64(kRax, kR8);
                        a.MulR(8, kR10);
                        a.AddRr(8, kRdx, kRcx);
                        a.Setcc(kCcB, kRsi);
                        a.OrRr(1, kRdi, kRsi);

                        if (is_signed) {
                            const uint32_t is_neg = a.NewLabel(), done_mul = a.NewLabel();
                            a.LoadMem(1, kRcx, kRbp, -dst_off + static_cast<int32_t>(ov_off));
                            a.TestR8Imm8(kRcx, 1);
                            a.Jcc(kCcNe, is_neg);
                            // Non-negative product: overflow if uov || (u_hi < 0)
                            a.TestRr(8, kRdx, kRdx);
                            a.Setcc(kCcS, kRsi);
                            a.OrRr(1, kRdi, kRsi);
                            a.Jmp(done_mul);
                            a.Bind(is_neg);
                            // Negate (RAX, RDX); overflow if uov || (neg != 0 && neg_hi >= 0)
                            a.XorR32R32(kRcx, kRcx);
                            a.NotR(8, kRax);
                            a.NotR(8, kRdx);
                            a.AddR64Imm32(kRax, 1);
                            a.AdcR64R64(kRdx, kRcx);
                            a.MovR64R64(kR8, kRax);
                            a.OrRr(8, kR8, kRdx);
                            a.Setcc(kCcNe, kRsi);
                            a.TestRr(8, kRdx, kRdx);
                            a.Setcc(kCcNs, kRcx);
                            a.AndRr(1, kRcx, kRsi);
                            a.OrRr(1, kRdi, kRcx);
                            a.Bind(done_mul);
                        }
                        a.StoreMem(8, kRbp, -dst_off, kRax);
                        a.StoreMem(8, kRbp, -dst_off + 8, kRdx);
                        a.StoreMem(1, kRbp, -dst_off + static_cast<int32_t>(ov_off), kRdi);
                        return;
                    }
                }
                const unsigned b = val_bytes(elem_ty);
                load_scalar_gpr(inst.args[0], elem_ty, kRax);
                load_scalar_gpr(inst.args[1], elem_ty, kRcx);
                if (sym.starts_with("llvm.sadd.")) {
                    a.AddRr(b, kRax, kRcx);
                    a.Setcc(kCcO, kRdx);
                } else if (sym.starts_with("llvm.uadd.")) {
                    a.AddRr(b, kRax, kRcx);
                    a.Setcc(kCcB, kRdx);
                } else if (sym.starts_with("llvm.ssub.")) {
                    a.SubRr(b, kRax, kRcx);
                    a.Setcc(kCcO, kRdx);
                } else if (sym.starts_with("llvm.usub.")) {
                    a.SubRr(b, kRax, kRcx);
                    a.Setcc(kCcB, kRdx);
                } else if (sym.starts_with("llvm.smul.")) {
                    a.ImulRr(b, kRax, kRcx);
                    a.Setcc(kCcO, kRdx);
                } else if (sym.starts_with("llvm.umul.")) {
                    a.MulR(b, kRcx);
                    a.Setcc(kCcB, kRdx);
                }
                a.StoreMem(b, kRbp, -dst_off, kRax);
                a.StoreMem(1, kRbp, -dst_off + static_cast<int32_t>(ov_off), kRdx);
                return;
            }
            if (sym == "llvm.fabs.f32") {
                load_scalar_gpr(inst.args[0], types_.f32(), kRax);
                a.MovImm64(kRcx, 0x7FFFFFFFULL);
                a.AndRr(4, kRax, kRcx);
                store_slot_gpr(inst.result, types_.f32(), kRax);
                return;
            }
            if (sym == "llvm.fabs.f64") {
                load_scalar_gpr(inst.args[0], types_.f64(), kRax);
                a.MovImm64(kRcx, 0x7FFFFFFFFFFFFFFFULL);
                a.AndRr(8, kRax, kRcx);
                store_slot_gpr(inst.result, types_.f64(), kRax);
                return;
            }
            if (sym == "llvm.sqrt.f32" || sym == "llvm.sqrt.f64") {
                const bool is_f64 = sym == "llvm.sqrt.f64";
                load_fp_xmm(inst.args[0], is_f64, kXmm0, kRax);
                a.FpBinop(is_f64, 0x51U, kXmm0, kXmm0);
                store_slot_fp(inst.result, is_f64, kXmm0);
                return;
            }
            if (sym == "llvm.copysign.f32" || sym == "llvm.copysign.f64") {
                const bool is_f64 = sym == "llvm.copysign.f64";
                const unsigned b = is_f64 ? 8U : 4U;
                load_scalar_gpr(inst.args[0], inst.type, kRax);
                load_scalar_gpr(inst.args[1], inst.type, kRcx);
                a.MovImm64(kRdx, is_f64 ? 0x7FFFFFFFFFFFFFFFULL : 0x7FFFFFFFULL);
                a.AndRr(b, kRax, kRdx);
                a.MovImm64(kRdx, is_f64 ? 0x8000000000000000ULL : 0x80000000ULL);
                a.AndRr(b, kRcx, kRdx);
                a.OrRr(b, kRax, kRcx);
                store_slot_gpr(inst.result, inst.type, kRax);
                return;
            }
            if (sym.starts_with("llvm.bswap.i")) {
                if (IsI128(inst.type)) {
                    load_i128(inst.args[0], kRax, kRdx);
                    a.BswapR(8, kRax);
                    a.BswapR(8, kRdx);
                    store_slot_i128(inst.result, kRdx, kRax);
                    return;
                }
                const unsigned b = val_bytes(inst.type);
                load_scalar_gpr(inst.args[0], inst.type, kRax);
                a.BswapR(b, kRax);
                store_slot_gpr(inst.result, inst.type, kRax);
                return;
            }
            if (sym.starts_with("llvm.ctlz.i")) {
                if (IsI128(inst.type)) {
                    load_i128(inst.args[0], kR8, kR9);
                    const uint32_t hi_nz = a.NewLabel(), lo_nz = a.NewLabel(),
                                   done = a.NewLabel();
                    a.TestRr(8, kR9, kR9);
                    a.Jcc(kCcNe, hi_nz);
                    a.TestRr(8, kR8, kR8);
                    a.Jcc(kCcNe, lo_nz);
                    a.MovImm64(kRax, 128);
                    a.Jmp(done);
                    a.Bind(hi_nz);
                    a.BsrR64R64(kRcx, kR9);
                    a.MovImm64(kRax, 63);
                    a.SubRr(8, kRax, kRcx);
                    a.Jmp(done);
                    a.Bind(lo_nz);
                    a.BsrR64R64(kRcx, kR8);
                    a.MovImm64(kRax, 127);
                    a.SubRr(8, kRax, kRcx);
                    a.Bind(done);
                    a.XorR32R32(kRdx, kRdx);
                    store_slot_i128(inst.result, kRax, kRdx);
                    return;
                }
                const unsigned bits = inst.type->bits;
                load_scalar_gpr(inst.args[0], inst.type, kRax);
                if (bits < 64) {
                    if (bits == 8) {
                        a.MovzxR64R8(kRax, kRax);
                    } else if (bits == 16) {
                        a.MovzxR64R16(kRax, kRax);
                    } else {
                        a.MovR32R32(kRax, kRax);
                    }
                }
                const uint32_t nonz = a.NewLabel(), done = a.NewLabel();
                a.TestRr(8, kRax, kRax);
                a.Jcc(kCcNe, nonz);
                a.MovImm64(kRax, bits);
                a.Jmp(done);
                a.Bind(nonz);
                a.BsrR64R64(kRcx, kRax);
                a.MovImm64(kRax, bits - 1);
                a.SubRr(8, kRax, kRcx);
                a.Bind(done);
                store_slot_gpr(inst.result, inst.type, kRax);
                return;
            }
            if (sym.starts_with("llvm.cttz.i")) {
                if (IsI128(inst.type)) {
                    load_i128(inst.args[0], kR8, kR9);
                    const uint32_t lo_nz = a.NewLabel(), hi_nz = a.NewLabel(),
                                   done = a.NewLabel();
                    a.TestRr(8, kR8, kR8);
                    a.Jcc(kCcNe, lo_nz);
                    a.TestRr(8, kR9, kR9);
                    a.Jcc(kCcNe, hi_nz);
                    a.MovImm64(kRax, 128);
                    a.Jmp(done);
                    a.Bind(lo_nz);
                    a.BsfR64R64(kRax, kR8);
                    a.Jmp(done);
                    a.Bind(hi_nz);
                    a.BsfR64R64(kRax, kR9);
                    a.AddR64Imm32(kRax, 64);
                    a.Bind(done);
                    a.XorR32R32(kRdx, kRdx);
                    store_slot_i128(inst.result, kRax, kRdx);
                    return;
                }
                const unsigned bits = inst.type->bits;
                load_scalar_gpr(inst.args[0], inst.type, kRax);
                if (bits < 64) {
                    if (bits == 8) {
                        a.MovzxR64R8(kRax, kRax);
                    } else if (bits == 16) {
                        a.MovzxR64R16(kRax, kRax);
                    } else {
                        a.MovR32R32(kRax, kRax);
                    }
                }
                const uint32_t nonz = a.NewLabel(), done = a.NewLabel();
                a.TestRr(8, kRax, kRax);
                a.Jcc(kCcNe, nonz);
                a.MovImm64(kRax, bits);
                a.Jmp(done);
                a.Bind(nonz);
                a.BsfR64R64(kRax, kRax);
                a.Bind(done);
                store_slot_gpr(inst.result, inst.type, kRax);
                return;
            }
            if (sym.starts_with("llvm.ctpop.i")) {
                if (IsI128(inst.type)) {
                    load_i128(inst.args[0], kRax, kR8);
                    a.XorR32R32(kRcx, kRcx);
                    auto pop_loop = [&](Reg r) {
                        const uint32_t lp = a.NewLabel(), dn = a.NewLabel();
                        a.Bind(lp);
                        a.TestRr(8, r, r);
                        a.Jcc(kCcE, dn);
                        a.MovR64R64(kRdx, r);
                        a.SubR64Imm32(kRdx, 1);
                        a.AndRr(8, r, kRdx);
                        a.AddR64Imm32(kRcx, 1);
                        a.Jmp(lp);
                        a.Bind(dn);
                    };
                    pop_loop(kRax);
                    pop_loop(kR8);
                    a.XorR32R32(kRdx, kRdx);
                    store_slot_i128(inst.result, kRcx, kRdx);
                    return;
                }
                const unsigned bits = inst.type->bits;
                load_scalar_gpr(inst.args[0], inst.type, kRax);
                if (bits == 8) {
                    a.MovzxR64R8(kRax, kRax);
                } else if (bits == 16) {
                    a.MovzxR64R16(kRax, kRax);
                } else if (bits == 32) {
                    a.MovR32R32(kRax, kRax);
                }
                // Portable Kernighan bit-count loop (works on all x86_64 CPUs, zero ISA req).
                a.XorR32R32(kRcx, kRcx);
                const uint32_t lp = a.NewLabel(), dn = a.NewLabel();
                a.Bind(lp);
                a.TestRr(8, kRax, kRax);
                a.Jcc(kCcE, dn);
                a.MovR64R64(kRdx, kRax);
                a.SubR64Imm32(kRdx, 1);
                a.AndRr(8, kRax, kRdx);
                a.AddR64Imm32(kRcx, 1);
                a.Jmp(lp);
                a.Bind(dn);
                store_slot_gpr(inst.result, inst.type, kRcx);
                return;
            }
            if (sym.starts_with("llvm.fshl.i") || sym.starts_with("llvm.fshr.i")) {
                const bool is_left = sym.starts_with("llvm.fshl.");
                if (IsI128(inst.type)) {
                    // fshl(hi, lo, s): (hi << (s%128)) | (lo >> (128 - s%128))
                    // fshr(hi, lo, s): (lo >> (s%128)) | (hi << (128 - s%128))
                    load_i128(inst.args[2], kRcx, kRax); // shift in CL
                    a.AndR64Imm32(kRcx, 127);
                    const uint32_t nonz = a.NewLabel(), done = a.NewLabel();
                    a.TestRr(4, kRcx, kRcx);
                    a.Jcc(kCcNe, nonz);
                    load_i128(is_left ? inst.args[0] : inst.args[1], kRax, kRdx);
                    a.Jmp(done);
                    a.Bind(nonz);
                    // Save shift s in R11
                    a.MovR64R64(kR11, kRcx);
                    auto shl128 = [&](Reg lo, Reg hi, Reg cnt_in_rcx) {
                        (void)cnt_in_rcx;
                        const uint32_t ge64 = a.NewLabel(), sd = a.NewLabel();
                        a.TestR8Imm8(kRcx, 64);
                        a.Jcc(kCcNe, ge64);
                        a.ShldR64R64Cl(hi, lo);
                        a.ShiftCl(8, 4 /* SHL */, lo);
                        a.Jmp(sd);
                        a.Bind(ge64);
                        a.MovR64R64(hi, lo);
                        a.ShiftCl(8, 4 /* SHL */, hi);
                        a.XorR32R32(lo, lo);
                        a.Bind(sd);
                    };
                    auto lshr128 = [&](Reg lo, Reg hi, Reg cnt_in_rcx) {
                        (void)cnt_in_rcx;
                        const uint32_t ge64 = a.NewLabel(), sd = a.NewLabel();
                        a.TestR8Imm8(kRcx, 64);
                        a.Jcc(kCcNe, ge64);
                        a.ShrdR64R64Cl(lo, hi);
                        a.ShiftCl(8, 5 /* SHR */, hi);
                        a.Jmp(sd);
                        a.Bind(ge64);
                        a.MovR64R64(lo, hi);
                        a.ShiftCl(8, 5 /* SHR */, lo);
                        a.XorR32R32(hi, hi);
                        a.Bind(sd);
                    };
                    if (is_left) {
                        load_i128(inst.args[0], kR8, kR9);
                        shl128(kR8, kR9, kRcx);
                        a.MovImm64(kRcx, 128);
                        a.SubRr(4, kRcx, kR11);
                        load_i128(inst.args[1], kRax, kRdx);
                        lshr128(kRax, kRdx, kRcx);
                        a.OrRr(8, kRax, kR8);
                        a.OrRr(8, kRdx, kR9);
                    } else {
                        load_i128(inst.args[1], kR8, kR9);
                        lshr128(kR8, kR9, kRcx);
                        a.MovImm64(kRcx, 128);
                        a.SubRr(4, kRcx, kR11);
                        load_i128(inst.args[0], kRax, kRdx);
                        shl128(kRax, kRdx, kRcx);
                        a.OrRr(8, kRax, kR8);
                        a.OrRr(8, kRdx, kR9);
                    }
                    a.Bind(done);
                    store_slot_i128(inst.result, kRax, kRdx);
                    return;
                }
                const unsigned bits = inst.type->bits;
                const unsigned b = val_bytes(inst.type);
                // fshl(hi, lo, s): ((hi << (s % W)) | (lo >> (W - s % W))) when s%W != 0 else hi
                // fshr(hi, lo, s): ((lo >> (s % W)) | (hi << (W - s % W))) when s%W != 0 else lo
                load_scalar_gpr(inst.args[0], inst.type, kR8);  // hi
                load_scalar_gpr(inst.args[1], inst.type, kR9);  // lo
                load_scalar_gpr(inst.args[2], inst.type, kRcx); // shift
                a.AndR64Imm32(kRcx, static_cast<int32_t>(bits - 1));
                const uint32_t nonz = a.NewLabel(), done = a.NewLabel();
                a.TestRr(4, kRcx, kRcx);
                a.Jcc(kCcNe, nonz);
                a.MovR64R64(kRax, is_left ? kR8 : kR9);
                a.Jmp(done);
                a.Bind(nonz);
                if (is_left) {
                    a.MovR64R64(kRax, kR8);
                    a.ShiftCl(b, 4 /* SHL */, kRax);
                    a.MovImm64(kRdx, bits);
                    a.SubRr(4, kRdx, kRcx);
                    a.MovR64R64(kRcx, kRdx);
                    a.MovR64R64(kRdx, kR9);
                    a.ShiftCl(b, 5 /* SHR */, kRdx);
                    a.OrRr(b, kRax, kRdx);
                } else {
                    a.MovR64R64(kRax, kR9);
                    a.ShiftCl(b, 5 /* SHR */, kRax);
                    a.MovImm64(kRdx, bits);
                    a.SubRr(4, kRdx, kRcx);
                    a.MovR64R64(kRcx, kRdx);
                    a.MovR64R64(kRdx, kR8);
                    a.ShiftCl(b, 4 /* SHL */, kRdx);
                    a.OrRr(b, kRax, kRdx);
                }
                a.Bind(done);
                store_slot_gpr(inst.result, inst.type, kRax);
                return;
            }
            if (sym.starts_with("llvm.abs.i")) {
                if (IsI128(inst.type)) {
                    load_i128(inst.args[0], kRax, kRdx);
                    a.TestRr(8, kRdx, kRdx);
                    const uint32_t done = a.NewLabel();
                    a.Jcc(kCcNs, done);
                    a.XorR32R32(kRcx, kRcx);
                    a.NegR(8, kRax);
                    a.AdcR64R64(kRdx, kRcx);
                    a.NegR(8, kRdx);
                    a.Bind(done);
                    store_slot_i128(inst.result, kRax, kRdx);
                } else {
                    const unsigned b = val_bytes(inst.type);
                    load_scalar_gpr(inst.args[0], inst.type, kRax);
                    a.TestRr(b, kRax, kRax);
                    const uint32_t done = a.NewLabel();
                    a.Jcc(kCcNs, done);
                    a.NegR(b, kRax);
                    a.Bind(done);
                    store_slot_gpr(inst.result, inst.type, kRax);
                }
                return;
            }
            Unsupported("unhandled intrinsic in emit: " + sym);
        };

        // Helper to emit a direct or indirect call
        auto emit_call = [&](const FastInst& inst, bool is_indirect) {
            const auto call_plan = PlanCallAbi(types_, inst.callee, is_windows_);
            const auto call_ret_plan = PlanReturnAbi(types_, inst.callee);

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
                        ? types_.ptr()
                        : inst.callee.params[leaf.param_index - (inst.callee.sret ? 1 : 0)];
                if (orig_ty->kind == IrTypeNode::Struct || orig_ty->kind == IrTypeNode::Array) {
                    const auto& fv = fn.vals[DecodeIdx(arg)];
                    if (fv.kind == ValKind::kPoison) {
                        a.XorR32R32(dst, dst);
                    } else {
                        a.LoadMem(val_bytes(leaf.type), dst, kRbp,
                                   -fv.rbp_off + static_cast<int32_t>(leaf.field_offset));
                    }
                } else if (IsI128(orig_ty)) {
                    const auto& fv = fn.vals[DecodeIdx(arg)];
                    if (fv.kind == ValKind::kImmInt) {
                        a.MovImm64(dst, leaf.field_offset == 0 ? fv.imm : fv.imm_hi);
                    } else if (fv.kind == ValKind::kPoison) {
                        a.XorR32R32(dst, dst);
                    } else if (fv.kind == ValKind::kSlot) {
                        a.LoadMem(8, dst, kRbp,
                                   -fv.rbp_off + static_cast<int32_t>(leaf.field_offset));
                    } else {
                        Unsupported("unexpected i128 call arg kind");
                    }
                } else {
                    load_scalar_gpr(arg, leaf.type, dst);
                }
                if (leaf.zext) {
                    if (leaf.type->kind == IrTypeNode::Int && leaf.type->bits == 1) {
                        a.AndR64Imm32(dst, 1);
                    } else if (leaf.type->kind == IrTypeNode::Int && leaf.type->bits == 8) {
                        a.MovzxR64R8(dst, dst);
                    } else if (leaf.type->kind == IrTypeNode::Int && leaf.type->bits == 16) {
                        a.MovzxR64R16(dst, dst);
                    }
                } else if (leaf.sext) {
                    if (leaf.type->kind == IrTypeNode::Int && leaf.type->bits == 8) {
                        a.MovsxR64R8(dst, dst);
                    } else if (leaf.type->kind == IrTypeNode::Int && leaf.type->bits == 16) {
                        a.MovsxR64R16(dst, dst);
                    }
                }
            };

            auto load_arg_leaf_fp = [&](const AbiParamLeaf& leaf, Xmm dst) {
                const Ref arg = all_args[leaf.param_index];
                const IrType orig_ty =
                    (inst.callee.sret && leaf.param_index == 0)
                        ? types_.ptr()
                        : inst.callee.params[leaf.param_index - (inst.callee.sret ? 1 : 0)];
                const bool is_f64 = leaf.type->kind == IrTypeNode::Double;
                if (orig_ty->kind == IrTypeNode::Struct || orig_ty->kind == IrTypeNode::Array) {
                    const auto& fv = fn.vals[DecodeIdx(arg)];
                    if (fv.kind == ValKind::kPoison) {
                        a.XorR32R32(kRax, kRax);
                        a.MovXmmGpr(is_f64, dst, kRax);
                    } else {
                        a.MovfpLoad(is_f64, dst, kRbp,
                                     -fv.rbp_off + static_cast<int32_t>(leaf.field_offset));
                    }
                } else {
                    load_fp_xmm(arg, is_f64, dst, kRax);
                }
            };

            // 1. Place all stack arguments first (so we can freely use RAX / XMM0)
            for (const auto& leaf : call_plan.leaves) {
                if (leaf.in_reg) {
                    continue;
                }
                const int32_t out_disp = (is_windows_ ? 32 : 0) + leaf.stack_slot * 8;
                if (leaf.is_fp) {
                    load_arg_leaf_fp(leaf, kXmm0);
                    a.MovfpStore(leaf.type->kind == IrTypeNode::Double, kRsp, out_disp, kXmm0);
                } else {
                    load_arg_leaf_gpr(leaf, kRax);
                    a.StoreMem(8, kRsp, out_disp, kRax);
                }
            }

            // 2. Load indirect target into R11 (never an argument register on Win64 or SysV!)
            if (is_indirect) {
                load_scalar_gpr(inst.a, types_.ptr(), kR11);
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
                if (is_windows_) {
                    // Win64 variadic calls require FP register args in slots 0..3 to also be
                    // mirrored into the corresponding integer registers (RCX, RDX, R8, R9).
                    static constexpr Reg kWinInt[4] = {kRcx, kRdx, kR8, kR9};
                    for (const auto& leaf : call_plan.leaves) {
                        if (leaf.in_reg && leaf.is_fp && leaf.reg < 4) {
                            a.MovGprXmm(true, kWinInt[leaf.reg], static_cast<Xmm>(leaf.reg));
                        }
                    }
                } else {
                    // SysV variadic calls pass the XMM count in AL.
                    a.MovImm64(kRax, call_plan.xmm_args);
                }
            }
            if (is_indirect) {
                a.CallR(kR11);
            } else {
                a.CallSym(lowering::symbol_of(inst.callee));
            }

            // 5. Store return value into result slot (and always pop any x87 return leaves).
            if (!call_ret_plan.is_void) {
                if (inst.result != 0) {
                    static constexpr Reg kRetInt[3] = {kRax, kRdx, kRcx};
                    static constexpr Xmm kRetFp[2] = {kXmm0, kXmm1};
                    const int32_t base_disp = -fn.vals[inst.result].rbp_off;
                    for (const auto& leaf : call_ret_plan.leaves) {
                        const int32_t d = base_disp + static_cast<int32_t>(leaf.offset);
                        if (leaf.is_fp) {
                            if (leaf.reg_idx < 2) {
                                a.MovfpStore(leaf.type->kind == IrTypeNode::Double, kRbp, d,
                                              kRetFp[leaf.reg_idx]);
                            } else {
                                // reg_idx 2 = ST(0), reg_idx 3 = ST(1); forward iteration pops
                                // ST(0) first, then ST(1).
                                a.X87Fstp(leaf.type->kind == IrTypeNode::Double, kRbp, d);
                            }
                        } else {
                            const Reg r = kRetInt[leaf.reg_idx];
                            if (leaf.type->kind == IrTypeNode::Int && leaf.type->bits == 1) {
                                a.AndR64Imm32(r, 1);
                            }
                            a.StoreMem(val_bytes(leaf.type), kRbp, d, r);
                        }
                    }
                } else {
                    for (const auto& leaf : call_ret_plan.leaves) {
                        if (leaf.is_fp && leaf.reg_idx >= 2) {
                            a.X87FstpSt0();
                        }
                    }
                }
            }
        };

        // 3. Emit each basic block (collecting --debug=lines entries if enabled)
        std::vector<DbgLineEntry> fn_lines;
        if (debug_lines_ && fn.has_debug) {
            if (fn.is_artificial) {
                fn_lines.push_back(DbgLineEntry{0U, 0U, 0U});
            } else if (fn.dbg_line > 0) {
                fn_lines.push_back(DbgLineEntry{0U, fn.dbg_line, 1U});
            }
        }
        for (uint32_t bi = 0; bi < static_cast<uint32_t>(fn.blocks.size()); ++bi) {
            a.Bind(blk_labels[bi]);
            const auto& blk = fn.blocks[bi];
            for (const auto& inst : blk.insts) {
                const uint32_t inst_start_off = static_cast<uint32_t>(a.Code().size());
                switch (inst.kind) {
                case InstKind::kLoad: {
                    load_scalar_gpr(inst.a, types_.ptr(), kR9);
                    if (IsFpType(inst.type)) {
                        const bool is_f64 = inst.type->kind == IrTypeNode::Double;
                        a.MovfpLoad(is_f64, kXmm0, kR9, 0);
                        store_slot_fp(inst.result, is_f64, kXmm0);
                    } else if (IsI128(inst.type)) {
                        a.LoadMem(8, kRax, kR9, 0);
                        a.LoadMem(8, kRdx, kR9, 8);
                        store_slot_i128(inst.result, kRax, kRdx);
                    } else if (IsScalarType(inst.type)) {
                        a.LoadMem(val_bytes(inst.type), kRax, kR9, 0);
                        store_slot_gpr(inst.result, inst.type, kRax);
                    } else {
                        const uint64_t sz = types_.alloc_size(inst.type);
                        a.LeaMem(kR10, kRbp, -fn.vals[inst.result].rbp_off);
                        emit_copy_bytes(kR10, kR9, sz);
                    }
                    break;
                }
                case InstKind::kStore: {
                    load_scalar_gpr(inst.b, types_.ptr(), kR9);
                    store_val_to_mem(inst.a, inst.type, kR9, 0);
                    break;
                }
                case InstKind::kAtomicLoad: {
                    const unsigned b = val_bytes(inst.type);
                    load_scalar_gpr(inst.a, types_.ptr(), kR9);
                    // On x86-64 TSO, naturally aligned MOV provides Acquire/SeqCst load semantics
                    // when paired with locked/XCHG SeqCst stores.
                    a.LoadMem(b, kRax, kR9, 0);
                    store_slot_gpr(inst.result, inst.type, kRax);
                    break;
                }
                case InstKind::kAtomicStore: {
                    const unsigned b = val_bytes(inst.type);
                    const auto order = static_cast<AtomicOrder>(inst.op);
                    load_scalar_gpr(inst.a, inst.type, kRax);
                    load_scalar_gpr(inst.b, types_.ptr(), kR9);
                    if (order == AtomicOrder::SeqCst) {
                        a.XchgMemR(b, kR9, 0, kRax); // implicitly locked full barrier
                    } else {
                        a.StoreMem(b, kR9, 0, kRax);
                    }
                    break;
                }
                case InstKind::kAtomicRmw: {
                    const unsigned b = val_bytes(inst.type);
                    const auto rmw = static_cast<AtomicRmw>(inst.op);
                    load_scalar_gpr(inst.a, types_.ptr(), kR9);
                    load_scalar_gpr(inst.b, inst.type, kRcx);
                    if (rmw == AtomicRmw::Xchg) {
                        a.XchgMemR(b, kR9, 0, kRcx);
                        store_slot_gpr(inst.result, inst.type, kRcx);
                    } else if (rmw == AtomicRmw::Add) {
                        a.LockXaddMemR(b, kR9, 0, kRcx);
                        store_slot_gpr(inst.result, inst.type, kRcx);
                    } else if (rmw == AtomicRmw::Sub) {
                        a.NegR(b, kRcx);
                        a.LockXaddMemR(b, kR9, 0, kRcx);
                        store_slot_gpr(inst.result, inst.type, kRcx);
                    } else {
                        // CAS retry loop: RAX = old, RDX = desired, RCX = rhs, R9 = ptr
                        a.LoadMem(b, kRax, kR9, 0);
                        const uint32_t retry = a.NewLabel();
                        a.Bind(retry);
                        a.MovR64R64(kRdx, kRax);
                        switch (rmw) {
                        case AtomicRmw::And:
                            a.AndRr(b, kRdx, kRcx);
                            break;
                        case AtomicRmw::Or:
                            a.OrRr(b, kRdx, kRcx);
                            break;
                        case AtomicRmw::Xor:
                            a.XorRr(b, kRdx, kRcx);
                            break;
                        case AtomicRmw::Nand:
                            a.AndRr(b, kRdx, kRcx);
                            a.NotR(b, kRdx);
                            break;
                        case AtomicRmw::Min: {
                            const uint32_t keep = a.NewLabel();
                            a.CmpRr(b, kRcx, kRdx);
                            a.Jcc(kCcGe, keep);
                            a.MovR64R64(kRdx, kRcx);
                            a.Bind(keep);
                            break;
                        }
                        case AtomicRmw::Max: {
                            const uint32_t keep = a.NewLabel();
                            a.CmpRr(b, kRcx, kRdx);
                            a.Jcc(kCcLe, keep);
                            a.MovR64R64(kRdx, kRcx);
                            a.Bind(keep);
                            break;
                        }
                        case AtomicRmw::UMin: {
                            const uint32_t keep = a.NewLabel();
                            a.CmpRr(b, kRcx, kRdx);
                            a.Jcc(kCcAe, keep);
                            a.MovR64R64(kRdx, kRcx);
                            a.Bind(keep);
                            break;
                        }
                        case AtomicRmw::UMax: {
                            const uint32_t keep = a.NewLabel();
                            a.CmpRr(b, kRcx, kRdx);
                            a.Jcc(kCcBe, keep);
                            a.MovR64R64(kRdx, kRcx);
                            a.Bind(keep);
                            break;
                        }
                        default:
                            Unsupported("unsupported atomic_rmw op");
                        }
                        a.LockCmpxchgMemR(b, kR9, 0, kRdx);
                        a.Jcc(kCcNe, retry);
                        store_slot_gpr(inst.result, inst.type, kRax);
                    }
                    break;
                }
                case InstKind::kCmpXchg: {
                    const unsigned b = val_bytes(inst.type2);
                    load_scalar_gpr(inst.a, types_.ptr(), kR9);
                    load_scalar_gpr(inst.b, inst.type2, kRax);
                    load_scalar_gpr(inst.c, inst.type2, kRcx);
                    a.LockCmpxchgMemR(b, kR9, 0, kRcx);
                    a.Setcc(kCcE, kRdx);
                    const int32_t dst_off = fn.vals[inst.result].rbp_off;
                    const uint64_t ok_off = PhysicalFieldOffset(types_, inst.type, 1);
                    a.StoreMem(b, kRbp, -dst_off, kRax);
                    a.StoreMem(1, kRbp, -dst_off + static_cast<int32_t>(ok_off), kRdx);
                    break;
                }
                case InstKind::kFence: {
                    const bool single_thread = inst.target1 != 0;
                    const auto order = static_cast<AtomicOrder>(inst.op);
                    if (!single_thread && order == AtomicOrder::SeqCst) {
                        a.Mfence();
                    }
                    break;
                }
                case InstKind::kGep: {
                    load_scalar_gpr(inst.a, types_.ptr(), kRax);
                    IrType cur_ty = inst.type2;
                    for (size_t i = 0; i < inst.gep_indices.size(); ++i) {
                        const IrType idx_ty = inst.gep_indices[i].first;
                        const Ref idx_ref = inst.gep_indices[i].second;
                        uint64_t stride = 0;
                        if (i == 0) {
                            stride = types_.alloc_size(cur_ty);
                        } else if (cur_ty->kind == IrTypeNode::Array) {
                            cur_ty = cur_ty->element;
                            stride = types_.alloc_size(cur_ty);
                        } else if (cur_ty->kind == IrTypeNode::Struct) {
                            const auto& fv = fn.vals[DecodeIdx(idx_ref)];
                            const auto fi = static_cast<size_t>(fv.imm);
                            const uint64_t foff = PhysicalFieldOffset(types_, cur_ty, fi);
                            if (foff != 0) {
                                if (foff >
                                    static_cast<uint64_t>(std::numeric_limits<int32_t>::max())) {
                                    Unsupported("struct field offset exceeds int32");
                                }
                                a.AddR64Imm32(kRax, static_cast<int32_t>(foff));
                            }
                            cur_ty = (*types_.fields(cur_ty))[fi];
                            continue;
                        }
                        if (stride == 0) {
                            continue;
                        }
                        if (IsFnRef(idx_ref) && fn.vals[DecodeIdx(idx_ref)].is_const_int) {
                            const auto& fv = fn.vals[DecodeIdx(idx_ref)];
                            int64_t ci = 0;
                            if (fv.type->bits == 64) {
                                ci = static_cast<int64_t>(fv.imm);
                            } else if (fv.type->bits == 32) {
                                ci = static_cast<int32_t>(fv.imm);
                            } else if (fv.type->bits == 16) {
                                ci = static_cast<int16_t>(fv.imm);
                            } else if (fv.type->bits == 8) {
                                const uint8_t u8 = static_cast<uint8_t>(fv.imm);
                                ci = (u8 & 0x80U) ? (static_cast<int64_t>(u8) - 256)
                                                  : static_cast<int64_t>(u8);
                            } else if (fv.type->bits == 1) {
                                ci = (fv.imm & 1ULL) ? -1LL : 0LL;
                            } else {
                                Unsupported("unsupported GEP index width");
                            }
                            const int64_t byte_off =
                                static_cast<int64_t>(static_cast<uint64_t>(ci) * stride);
                            if (byte_off != 0) {
                                if (byte_off >= std::numeric_limits<int32_t>::min() &&
                                    byte_off <= std::numeric_limits<int32_t>::max()) {
                                    a.AddR64Imm32(kRax, static_cast<int32_t>(byte_off));
                                } else {
                                    a.MovImm64(kRcx, static_cast<uint64_t>(byte_off));
                                    a.AddRr(8, kRax, kRcx);
                                }
                            }
                        } else {
                            load_scalar_gpr(idx_ref, idx_ty, kRcx);
                            if (idx_ty->bits == 32) {
                                a.MovsxR64R32(kRcx, kRcx);
                            } else if (idx_ty->bits == 16) {
                                a.MovsxR64R16(kRcx, kRcx);
                            } else if (idx_ty->bits == 8) {
                                a.MovsxR64R8(kRcx, kRcx);
                            } else if (idx_ty->bits == 1) {
                                a.AndR64Imm32(kRcx, 1);
                                a.NegR64(kRcx);
                            } else if (idx_ty->bits != 64) {
                                Unsupported("unsupported GEP index width");
                            }
                            if (stride != 1) {
                                a.MovImm64(kRdx, stride);
                                a.ImulRr(8, kRcx, kRdx);
                            }
                            a.AddRr(8, kRax, kRcx);
                        }
                    }
                    store_slot_gpr(inst.result, types_.ptr(), kRax);
                    break;
                }
                case InstKind::kICmp: {
                    const auto pred = static_cast<Pred>(inst.op);
                    if (IsI128(inst.type)) {
                        load_i128(inst.a, kRax, kRdx);
                        load_i128(inst.b, kRcx, kR8);
                        if (pred == Pred::Eq || pred == Pred::Ne) {
                            a.XorRr(8, kRax, kRcx);
                            a.XorRr(8, kRdx, kR8);
                            a.OrRr(8, kRax, kRdx);
                            a.Setcc(pred == Pred::Eq ? kCcE : kCcNe, kRax);
                        } else {
                            Cc hi_cc = kCcL;
                            Cc lo_cc = kCcB;
                            switch (pred) {
                            case Pred::Slt:
                                hi_cc = kCcL;
                                lo_cc = kCcB;
                                break;
                            case Pred::Sle:
                                hi_cc = kCcL;
                                lo_cc = kCcBe;
                                break;
                            case Pred::Sgt:
                                hi_cc = kCcG;
                                lo_cc = kCcA;
                                break;
                            case Pred::Sge:
                                hi_cc = kCcG;
                                lo_cc = kCcAe;
                                break;
                            case Pred::Ult:
                                hi_cc = kCcB;
                                lo_cc = kCcB;
                                break;
                            case Pred::Ule:
                                hi_cc = kCcB;
                                lo_cc = kCcBe;
                                break;
                            case Pred::Ugt:
                                hi_cc = kCcA;
                                lo_cc = kCcA;
                                break;
                            case Pred::Uge:
                                hi_cc = kCcA;
                                lo_cc = kCcAe;
                                break;
                            default:
                                break;
                            }
                            const uint32_t hi_eq = a.NewLabel(), done = a.NewLabel();
                            a.CmpRr(8, kRdx, kR8);
                            a.Jcc(kCcE, hi_eq);
                            a.Setcc(hi_cc, kRax);
                            a.Jmp(done);
                            a.Bind(hi_eq);
                            a.CmpRr(8, kRax, kRcx);
                            a.Setcc(lo_cc, kRax);
                            a.Bind(done);
                        }
                        store_slot_gpr(inst.result, types_.i1(), kRax);
                        break;
                    }
                    const unsigned b = val_bytes(inst.type);
                    load_scalar_gpr(inst.a, inst.type, kRax);
                    load_scalar_gpr(inst.b, inst.type, kRcx);
                    if (inst.type->kind == IrTypeNode::Int && inst.type->bits == 1) {
                        a.AndR64Imm32(kRax, 1);
                        a.AndR64Imm32(kRcx, 1);
                        if (pred == Pred::Slt || pred == Pred::Sle || pred == Pred::Sgt ||
                            pred == Pred::Sge) {
                            a.NegR64(kRax);
                            a.NegR64(kRcx);
                        }
                    }
                    a.CmpRr(b, kRax, kRcx);
                    Cc cc = kCcE;
                    switch (pred) {
                    case Pred::Eq:
                        cc = kCcE;
                        break;
                    case Pred::Ne:
                        cc = kCcNe;
                        break;
                    case Pred::Slt:
                        cc = kCcL;
                        break;
                    case Pred::Sle:
                        cc = kCcLe;
                        break;
                    case Pred::Sgt:
                        cc = kCcG;
                        break;
                    case Pred::Sge:
                        cc = kCcGe;
                        break;
                    case Pred::Ult:
                        cc = kCcB;
                        break;
                    case Pred::Ule:
                        cc = kCcBe;
                        break;
                    case Pred::Ugt:
                        cc = kCcA;
                        break;
                    case Pred::Uge:
                        cc = kCcAe;
                        break;
                    }
                    a.Setcc(cc, kRax);
                    store_slot_gpr(inst.result, types_.i1(), kRax);
                    break;
                }
                case InstKind::kFCmp: {
                    const bool is_f64 = inst.type->kind == IrTypeNode::Double;
                    load_fp_xmm(inst.a, is_f64, kXmm0, kRax);
                    load_fp_xmm(inst.b, is_f64, kXmm1, kRax);
                    switch (static_cast<FPred>(inst.op)) {
                    case FPred::Oeq:
                        a.Ucomi(is_f64, kXmm0, kXmm1);
                        a.Setcc(kCcNp, kRax);
                        a.Setcc(kCcE, kRcx);
                        a.AndRr(1, kRax, kRcx);
                        break;
                    case FPred::Une:
                        a.Ucomi(is_f64, kXmm0, kXmm1);
                        a.Setcc(kCcP, kRax);
                        a.Setcc(kCcNe, kRcx);
                        a.OrRr(1, kRax, kRcx);
                        break;
                    case FPred::Ogt:
                        a.Ucomi(is_f64, kXmm0, kXmm1);
                        a.Setcc(kCcA, kRax);
                        break;
                    case FPred::Oge:
                        a.Ucomi(is_f64, kXmm0, kXmm1);
                        a.Setcc(kCcAe, kRax);
                        break;
                    case FPred::Olt:
                        a.Ucomi(is_f64, kXmm1, kXmm0);
                        a.Setcc(kCcA, kRax);
                        break;
                    case FPred::Ole:
                        a.Ucomi(is_f64, kXmm1, kXmm0);
                        a.Setcc(kCcAe, kRax);
                        break;
                    case FPred::Uno:
                        a.Ucomi(is_f64, kXmm0, kXmm1);
                        a.Setcc(kCcP, kRax);
                        break;
                    }
                    store_slot_gpr(inst.result, types_.i1(), kRax);
                    break;
                }
                case InstKind::kSelect: {
                    load_scalar_gpr(inst.a, types_.i1(), kRax);
                    const uint32_t take_b = a.NewLabel(), done = a.NewLabel();
                    a.TestR8Imm8(kRax, 1);
                    a.Jcc(kCcE, take_b);
                    store_val_to_mem(inst.b, inst.type, kRbp, -fn.vals[inst.result].rbp_off);
                    a.Jmp(done);
                    a.Bind(take_b);
                    store_val_to_mem(inst.c, inst.type, kRbp, -fn.vals[inst.result].rbp_off);
                    a.Bind(done);
                    break;
                }
                case InstKind::kBinary: {
                    const auto bop = static_cast<BinOp>(inst.op);
                    if (IsFpType(inst.type)) {
                        const bool is_f64 = inst.type->kind == IrTypeNode::Double;
                        load_fp_xmm(inst.a, is_f64, kXmm0, kRax);
                        load_fp_xmm(inst.b, is_f64, kXmm1, kRax);
                        uint8_t fp_op = 0x58U;
                        if (bop == BinOp::FSub) {
                            fp_op = 0x5CU;
                        } else if (bop == BinOp::FMul) {
                            fp_op = 0x59U;
                        } else if (bop == BinOp::FDiv) {
                            fp_op = 0x5EU;
                        }
                        a.FpBinop(is_f64, fp_op, kXmm0, kXmm1);
                        store_slot_fp(inst.result, is_f64, kXmm0);
                        break;
                    }
                    if (IsI128(inst.type)) {
                        if (bop == BinOp::SDiv || bop == BinOp::ExactSDiv || bop == BinOp::UDiv ||
                            bop == BinOp::SRem || bop == BinOp::URem) {
                            const char* rt_sym = (bop == BinOp::UDiv)   ? "__udivti3"
                                                 : (bop == BinOp::URem) ? "__umodti3"
                                                 : (bop == BinOp::SRem) ? "__modti3"
                                                                        : "__divti3";
                            if (is_windows_) {
                                // Win64 clang_rt.builtins ABI: (&a in RCX, &b in RDX) -> XMM0!
                                load_i128(inst.a, kRax, kRdx);
                                a.StoreMem(8, kRbp, -i128_tmp_a, kRax);
                                a.StoreMem(8, kRbp, -i128_tmp_a + 8, kRdx);
                                load_i128(inst.b, kRax, kRdx);
                                a.StoreMem(8, kRbp, -i128_tmp_b, kRax);
                                a.StoreMem(8, kRbp, -i128_tmp_b + 8, kRdx);
                                a.LeaMem(kRcx, kRbp, -i128_tmp_a);
                                a.LeaMem(kRdx, kRbp, -i128_tmp_b);
                                a.CallSym(rt_sym);
                                a.MovGprXmm(true, kRax, kXmm0);
                                a.Pshufd(kXmm0, kXmm0, 0xEEU);
                                a.MovGprXmm(true, kRdx, kXmm0);
                                store_slot_i128(inst.result, kRax, kRdx);
                            } else {
                                // Linux SysV ABI: (RDI:RSI, RDX:RCX) -> RAX:RDX
                                load_i128(inst.a, kRdi, kRsi);
                                load_i128(inst.b, kRdx, kRcx);
                                a.CallSym(rt_sym);
                                store_slot_i128(inst.result, kRax, kRdx);
                            }
                            break;
                        }
                        if (bop == BinOp::Mul) {
                            load_i128(inst.a, kRax, kR8);
                            load_i128(inst.b, kRcx, kR9);
                            a.ImulRr(8, kR8, kRcx); // a_hi * b_lo
                            a.ImulRr(8, kR9, kRax); // b_hi * a_lo
                            a.AddRr(8, kR8, kR9);
                            a.MulR(8, kRcx); // a_lo * b_lo -> RDX:RAX
                            a.AddRr(8, kRdx, kR8);
                            store_slot_i128(inst.result, kRax, kRdx);
                            break;
                        }
                        load_i128(inst.a, kRax, kRdx);
                        load_i128(inst.b, kRcx, kR8);
                        switch (bop) {
                        case BinOp::Add:
                            a.AddRr(8, kRax, kRcx);
                            a.AdcR64R64(kRdx, kR8);
                            break;
                        case BinOp::Sub:
                            a.SubRr(8, kRax, kRcx);
                            a.SbbR64R64(kRdx, kR8);
                            break;
                        case BinOp::And:
                            a.AndRr(8, kRax, kRcx);
                            a.AndRr(8, kRdx, kR8);
                            break;
                        case BinOp::Or:
                            a.OrRr(8, kRax, kRcx);
                            a.OrRr(8, kRdx, kR8);
                            break;
                        case BinOp::Xor:
                            a.XorRr(8, kRax, kRcx);
                            a.XorRr(8, kRdx, kR8);
                            break;
                        case BinOp::Shl: {
                            const uint32_t ge64 = a.NewLabel(), done = a.NewLabel();
                            a.TestR8Imm8(kRcx, 64);
                            a.Jcc(kCcNe, ge64);
                            a.ShldR64R64Cl(kRdx, kRax);
                            a.ShiftCl(8, 4 /* SHL */, kRax);
                            a.Jmp(done);
                            a.Bind(ge64);
                            a.MovR64R64(kRdx, kRax);
                            a.ShiftCl(8, 4 /* SHL */, kRdx);
                            a.XorR32R32(kRax, kRax);
                            a.Bind(done);
                            break;
                        }
                        case BinOp::LShr: {
                            const uint32_t ge64 = a.NewLabel(), done = a.NewLabel();
                            a.TestR8Imm8(kRcx, 64);
                            a.Jcc(kCcNe, ge64);
                            a.ShrdR64R64Cl(kRax, kRdx);
                            a.ShiftCl(8, 5 /* SHR */, kRdx);
                            a.Jmp(done);
                            a.Bind(ge64);
                            a.MovR64R64(kRax, kRdx);
                            a.ShiftCl(8, 5 /* SHR */, kRax);
                            a.XorR32R32(kRdx, kRdx);
                            a.Bind(done);
                            break;
                        }
                        case BinOp::AShr: {
                            const uint32_t ge64 = a.NewLabel(), done = a.NewLabel();
                            a.TestR8Imm8(kRcx, 64);
                            a.Jcc(kCcNe, ge64);
                            a.ShrdR64R64Cl(kRax, kRdx);
                            a.ShiftCl(8, 7 /* SAR */, kRdx);
                            a.Jmp(done);
                            a.Bind(ge64);
                            a.MovR64R64(kRax, kRdx);
                            a.ShiftCl(8, 7 /* SAR */, kRax);
                            a.ShiftImm8(8, 7 /* SAR */, kRdx, 63);
                            a.Bind(done);
                            break;
                        }
                        default:
                            Unsupported("unsupported i128 binary op");
                        }
                        store_slot_i128(inst.result, kRax, kRdx);
                        break;
                    }
                    const unsigned b = val_bytes(inst.type);
                    load_scalar_gpr(inst.a, inst.type, kRax);
                    load_scalar_gpr(inst.b, inst.type, kRcx);
                    switch (bop) {
                    case BinOp::Add:
                        a.AddRr(b, kRax, kRcx);
                        break;
                    case BinOp::Sub:
                        a.SubRr(b, kRax, kRcx);
                        break;
                    case BinOp::Mul:
                        a.ImulRr(b, kRax, kRcx);
                        break;
                    case BinOp::SDiv:
                    case BinOp::ExactSDiv:
                        a.Divmod(b, true, false, kRcx);
                        break;
                    case BinOp::UDiv:
                        a.Divmod(b, false, false, kRcx);
                        break;
                    case BinOp::SRem:
                        a.Divmod(b, true, true, kRcx);
                        break;
                    case BinOp::URem:
                        a.Divmod(b, false, true, kRcx);
                        break;
                    case BinOp::Shl:
                        a.ShiftCl(b, 4, kRax);
                        break;
                    case BinOp::LShr:
                        a.ShiftCl(b, 5, kRax);
                        break;
                    case BinOp::AShr:
                        a.ShiftCl(b, 7, kRax);
                        break;
                    case BinOp::And:
                        a.AndRr(b, kRax, kRcx);
                        break;
                    case BinOp::Or:
                        a.OrRr(b, kRax, kRcx);
                        break;
                    case BinOp::Xor:
                        a.XorRr(b, kRax, kRcx);
                        break;
                    default:
                        Unsupported("unsupported binary op");
                    }
                    if (inst.type->kind == IrTypeNode::Int && inst.type->bits == 1) {
                        a.AndR64Imm32(kRax, 1);
                    }
                    store_slot_gpr(inst.result, inst.type, kRax);
                    break;
                }
                case InstKind::kFNeg: {
                    const bool is_f64 = inst.type->kind == IrTypeNode::Double;
                    const unsigned b = is_f64 ? 8U : 4U;
                    load_scalar_gpr(inst.a, inst.type, kRax);
                    a.MovImm64(kRcx, is_f64 ? 0x8000000000000000ULL : 0x80000000ULL);
                    a.XorRr(b, kRax, kRcx);
                    store_slot_gpr(inst.result, inst.type, kRax);
                    break;
                }
                case InstKind::kCast: {
                    const auto cop = static_cast<CastOp>(inst.op);
                    const IrType from = inst.type2;
                    const IrType to = inst.type;
                    switch (cop) {
                    case CastOp::Zext:
                        load_scalar_gpr(inst.a, from, kRax);
                        if (from->bits == 1) {
                            a.AndR64Imm32(kRax, 1);
                        } else if (from->bits == 8) {
                            a.MovzxR64R8(kRax, kRax);
                        } else if (from->bits == 16) {
                            a.MovzxR64R16(kRax, kRax);
                        } else if (from->bits == 32) {
                            a.MovR32R32(kRax, kRax);
                        }
                        if (IsI128(to)) {
                            a.XorR32R32(kRdx, kRdx);
                            store_slot_i128(inst.result, kRax, kRdx);
                        } else {
                            store_slot_gpr(inst.result, to, kRax);
                        }
                        break;
                    case CastOp::Sext:
                        load_scalar_gpr(inst.a, from, kRax);
                        if (from->bits == 1) {
                            a.AndR64Imm32(kRax, 1);
                            a.NegR64(kRax);
                        } else if (from->bits == 8) {
                            a.MovsxR64R8(kRax, kRax);
                        } else if (from->bits == 16) {
                            a.MovsxR64R16(kRax, kRax);
                        } else if (from->bits == 32) {
                            a.MovsxR64R32(kRax, kRax);
                        }
                        if (IsI128(to)) {
                            a.MovR64R64(kRdx, kRax);
                            a.ShiftImm8(8, 7 /* SAR */, kRdx, 63);
                            store_slot_i128(inst.result, kRax, kRdx);
                        } else {
                            store_slot_gpr(inst.result, to, kRax);
                        }
                        break;
                    case CastOp::Trunc:
                        if (IsI128(from)) {
                            load_i128(inst.a, kRax, kRdx);
                        } else {
                            load_scalar_gpr(inst.a, from, kRax);
                        }
                        if (to->bits == 1) {
                            a.AndR64Imm32(kRax, 1);
                        }
                        store_slot_gpr(inst.result, to, kRax);
                        break;
                    case CastOp::PtrToInt:
                    case CastOp::PtrToAddr:
                    case CastOp::IntToPtr:
                        load_scalar_gpr(inst.a, from, kRax);
                        store_slot_gpr(inst.result, to, kRax);
                        break;
                    case CastOp::Bitcast: {
                        const uint64_t sz_from = types_.alloc_size(from);
                        const uint64_t sz_to = types_.alloc_size(to);
                        if (sz_from != sz_to) {
                            Unsupported("bitcast size mismatch");
                        }
                        store_val_to_mem(inst.a, from, kRbp, -fn.vals[inst.result].rbp_off);
                        break;
                    }
                    case CastOp::FPExt:
                        load_fp_xmm(inst.a, false, kXmm0, kRax);
                        a.Cvtss2sd(kXmm0, kXmm0);
                        store_slot_fp(inst.result, true, kXmm0);
                        break;
                    case CastOp::FPTrunc:
                        load_fp_xmm(inst.a, true, kXmm0, kRax);
                        a.Cvtsd2ss(kXmm0, kXmm0);
                        store_slot_fp(inst.result, false, kXmm0);
                        break;
                    case CastOp::SIToFP: {
                        const bool is_f64 = to->kind == IrTypeNode::Double;
                        if (IsI128(from)) {
                            const char* rt_sym = is_f64 ? "__floattidf" : "__floattisf";
                            if (is_windows_) {
                                load_i128(inst.a, kRax, kRdx);
                                a.StoreMem(8, kRbp, -i128_tmp_a, kRax);
                                a.StoreMem(8, kRbp, -i128_tmp_a + 8, kRdx);
                                a.LeaMem(kRcx, kRbp, -i128_tmp_a);
                                a.CallSym(rt_sym);
                            } else {
                                load_i128(inst.a, kRdi, kRsi);
                                a.CallSym(rt_sym);
                            }
                            store_slot_fp(inst.result, is_f64, kXmm0);
                            break;
                        }
                        load_scalar_gpr(inst.a, from, kRax);
                        if (from->bits == 1) {
                            a.AndR64Imm32(kRax, 1);
                            a.NegR64(kRax);
                        } else if (from->bits == 8) {
                            a.MovsxR64R8(kRax, kRax);
                        } else if (from->bits == 16) {
                            a.MovsxR64R16(kRax, kRax);
                        } else if (from->bits == 32) {
                            a.MovsxR64R32(kRax, kRax);
                        }
                        a.CvtSi2fp(is_f64, true, kXmm0, kRax);
                        store_slot_fp(inst.result, is_f64, kXmm0);
                        break;
                    }
                    case CastOp::UIToFP: {
                        const bool is_f64 = to->kind == IrTypeNode::Double;
                        if (IsI128(from)) {
                            const char* rt_sym = is_f64 ? "__floatuntidf" : "__floatuntisf";
                            if (is_windows_) {
                                load_i128(inst.a, kRax, kRdx);
                                a.StoreMem(8, kRbp, -i128_tmp_a, kRax);
                                a.StoreMem(8, kRbp, -i128_tmp_a + 8, kRdx);
                                a.LeaMem(kRcx, kRbp, -i128_tmp_a);
                                a.CallSym(rt_sym);
                            } else {
                                load_i128(inst.a, kRdi, kRsi);
                                a.CallSym(rt_sym);
                            }
                            store_slot_fp(inst.result, is_f64, kXmm0);
                            break;
                        }
                        load_scalar_gpr(inst.a, from, kRax);
                        if (from->bits < 64) {
                            if (from->bits == 1) {
                                a.AndR64Imm32(kRax, 1);
                            } else if (from->bits == 8) {
                                a.MovzxR64R8(kRax, kRax);
                            } else if (from->bits == 16) {
                                a.MovzxR64R16(kRax, kRax);
                            } else if (from->bits == 32) {
                                a.MovR32R32(kRax, kRax);
                            }
                            a.CvtSi2fp(is_f64, true, kXmm0, kRax);
                        } else {
                            const uint32_t big = a.NewLabel(), done = a.NewLabel();
                            a.TestRr(8, kRax, kRax);
                            a.Jcc(kCcS, big);
                            a.CvtSi2fp(is_f64, true, kXmm0, kRax);
                            a.Jmp(done);
                            a.Bind(big);
                            // (x >> 1) | (x & 1), convert, double
                            a.MovR64R64(kRcx, kRax);
                            a.ShiftImm8(8, 5 /* SHR */, kRax, 1);
                            a.AndR64Imm32(kRcx, 1);
                            a.OrRr(8, kRax, kRcx);
                            a.CvtSi2fp(is_f64, true, kXmm0, kRax);
                            a.FpBinop(is_f64, 0x58U /* ADD */, kXmm0, kXmm0);
                            a.Bind(done);
                        }
                        store_slot_fp(inst.result, is_f64, kXmm0);
                        break;
                    }
                    case CastOp::FPToSI: {
                        const bool is_f64 = from->kind == IrTypeNode::Double;
                        load_fp_xmm(inst.a, is_f64, kXmm0, kRax);
                        if (IsI128(to)) {
                            const char* rt_sym = is_f64 ? "__fixdfti" : "__fixsfti";
                            a.CallSym(rt_sym);
                            if (is_windows_) {
                                a.MovGprXmm(true, kRax, kXmm0);
                                a.Pshufd(kXmm0, kXmm0, 0xEEU);
                                a.MovGprXmm(true, kRdx, kXmm0);
                            }
                            store_slot_i128(inst.result, kRax, kRdx);
                            break;
                        }
                        a.CvttFp2si(is_f64, true, kRax, kXmm0);
                        store_slot_gpr(inst.result, to, kRax);
                        break;
                    }
                    case CastOp::FPToUI: {
                        const bool is_f64 = from->kind == IrTypeNode::Double;
                        load_fp_xmm(inst.a, is_f64, kXmm0, kRax);
                        if (IsI128(to)) {
                            const char* rt_sym = is_f64 ? "__fixunsdfti" : "__fixunssfti";
                            a.CallSym(rt_sym);
                            if (is_windows_) {
                                a.MovGprXmm(true, kRax, kXmm0);
                                a.Pshufd(kXmm0, kXmm0, 0xEEU);
                                a.MovGprXmm(true, kRdx, kXmm0);
                            }
                            store_slot_i128(inst.result, kRax, kRdx);
                            break;
                        }
                        if (to->bits < 64) {
                            a.CvttFp2si(is_f64, true, kRax, kXmm0);
                        } else {
                            // Compare against 2^63: 0x43E0000000000000 (f64) or 0x5F000000 (f32)
                            a.MovImm64(kRcx, is_f64 ? 0x43E0000000000000ULL : 0x5F000000ULL);
                            a.MovXmmGpr(is_f64, kXmm1, kRcx);
                            const uint32_t big = a.NewLabel(), done = a.NewLabel();
                            a.Ucomi(is_f64, kXmm0, kXmm1);
                            a.Jcc(kCcAe, big);
                            a.CvttFp2si(is_f64, true, kRax, kXmm0);
                            a.Jmp(done);
                            a.Bind(big);
                            a.FpBinop(is_f64, 0x5CU /* SUB */, kXmm0, kXmm1);
                            a.CvttFp2si(is_f64, true, kRax, kXmm0);
                            a.MovImm64(kRcx, 0x8000000000000000ULL);
                            a.XorRr(8, kRax, kRcx);
                            a.Bind(done);
                        }
                        store_slot_gpr(inst.result, to, kRax);
                        break;
                    }
                    }
                    break;
                }
                case InstKind::kExtract: {
                    const uint64_t foff = PhysicalFieldOffset(types_, inst.type2, inst.op);
                    const uint64_t fsz = types_.alloc_size(inst.type);
                    if (fsz == 0) {
                        break;
                    }
                    const auto& agg_v = fn.vals[DecodeIdx(inst.a)];
                    if (agg_v.kind == ValKind::kPoison) {
                        a.LeaMem(kR10, kRbp, -fn.vals[inst.result].rbp_off);
                        emit_zero_bytes(kR10, fsz);
                    } else {
                        a.LeaMem(kR10, kRbp, -fn.vals[inst.result].rbp_off);
                        a.LeaMem(kR11, kRbp, -agg_v.rbp_off + static_cast<int32_t>(foff));
                        emit_copy_bytes(kR10, kR11, fsz);
                    }
                    break;
                }
                case InstKind::kInsert: {
                    const uint64_t agg_sz = types_.alloc_size(inst.type);
                    const int32_t dst_off = fn.vals[inst.result].rbp_off;
                    const auto& agg_v = fn.vals[DecodeIdx(inst.a)];
                    if (agg_v.kind == ValKind::kPoison) {
                        a.LeaMem(kR10, kRbp, -dst_off);
                        emit_zero_bytes(kR10, agg_sz);
                    } else if (agg_sz > 0) {
                        a.LeaMem(kR10, kRbp, -dst_off);
                        a.LeaMem(kR11, kRbp, -agg_v.rbp_off);
                        emit_copy_bytes(kR10, kR11, agg_sz);
                    }
                    const uint64_t foff = PhysicalFieldOffset(types_, inst.type, inst.op);
                    store_val_to_mem(inst.c, inst.type2, kRbp,
                                     -dst_off + static_cast<int32_t>(foff));
                    break;
                }
                case InstKind::kCall: {
                    const std::string sym = lowering::symbol_of(inst.callee);
                    if (sym.starts_with("llvm.")) {
                        emit_intrinsic(inst);
                    } else {
                        emit_call(inst, false);
                    }
                    break;
                }
                case InstKind::kCallIndirect: {
                    emit_call(inst, true);
                    break;
                }
                case InstKind::kBr: {
                    emit_phi_copies(bi, inst.target1);
                    if (inst.target1 != bi + 1) {
                        a.Jmp(blk_labels[inst.target1]);
                    }
                    break;
                }
                case InstKind::kCondBr: {
                    load_scalar_gpr(inst.a, types_.i1(), kRax);
                    a.TestR8Imm8(kRax, 1);
                    const bool yes_phi = has_phi_copies(bi, inst.target1);
                    const bool no_phi = has_phi_copies(bi, inst.target2);
                    if (!yes_phi && !no_phi) {
                        a.Jcc(kCcNe, blk_labels[inst.target1]);
                        if (inst.target2 != bi + 1) {
                            a.Jmp(blk_labels[inst.target2]);
                        }
                    } else {
                        const uint32_t no_tramp = a.NewLabel();
                        a.Jcc(kCcE, no_tramp);
                        emit_phi_copies(bi, inst.target1);
                        a.Jmp(blk_labels[inst.target1]);
                        a.Bind(no_tramp);
                        emit_phi_copies(bi, inst.target2);
                        if (inst.target2 != bi + 1) {
                            a.Jmp(blk_labels[inst.target2]);
                        }
                    }
                    break;
                }
                case InstKind::kSwitch: {
                    if (IsI128(inst.type)) {
                        load_i128(inst.a, kR8, kR9);
                        for (const auto& [case_ref, target_blk] : inst.switch_cases) {
                            load_i128(case_ref, kRax, kRdx);
                            a.XorRr(8, kRax, kR8);
                            a.XorRr(8, kRdx, kR9);
                            a.OrRr(8, kRax, kRdx);
                            if (!has_phi_copies(bi, target_blk)) {
                                a.Jcc(kCcE, blk_labels[target_blk]);
                            } else {
                                const uint32_t next_cmp = a.NewLabel();
                                a.Jcc(kCcNe, next_cmp);
                                emit_phi_copies(bi, target_blk);
                                a.Jmp(blk_labels[target_blk]);
                                a.Bind(next_cmp);
                            }
                        }
                        emit_phi_copies(bi, inst.target1);
                        a.Jmp(blk_labels[inst.target1]);
                        break;
                    }
                    const unsigned b = val_bytes(inst.type);
                    const bool is_i1 = inst.type->kind == IrTypeNode::Int && inst.type->bits == 1;
                    load_scalar_gpr(inst.a, inst.type, kRax);
                    if (is_i1) {
                        a.AndR64Imm32(kRax, 1);
                    }
                    for (const auto& [case_ref, target_blk] : inst.switch_cases) {
                        load_scalar_gpr(case_ref, inst.type, kRcx);
                        if (is_i1) {
                            a.AndR64Imm32(kRcx, 1);
                        }
                        a.CmpRr(b, kRax, kRcx);
                        if (!has_phi_copies(bi, target_blk)) {
                            a.Jcc(kCcE, blk_labels[target_blk]);
                        } else {
                            const uint32_t next_cmp = a.NewLabel();
                            a.Jcc(kCcNe, next_cmp);
                            emit_phi_copies(bi, target_blk);
                            a.Jmp(blk_labels[target_blk]);
                            a.Bind(next_cmp);
                        }
                    }
                    emit_phi_copies(bi, inst.target1);
                    a.Jmp(blk_labels[inst.target1]);
                    break;
                }
                case InstKind::kRet: {
                    if (!ret_plan.is_void) {
                        static constexpr Reg kRetInt[3] = {kRax, kRdx, kRcx};
                        static constexpr Xmm kRetFp[2] = {kXmm0, kXmm1};
                        if (!ret_plan.is_struct && IsI128(fn.callee.result)) {
                            load_i128(inst.a, kRax, kRdx);
                        } else if (!ret_plan.is_struct) {
                            const auto& leaf = ret_plan.leaves[0];
                            if (leaf.is_fp) {
                                load_fp_xmm(inst.a, leaf.type->kind == IrTypeNode::Double, kXmm0,
                                            kRax);
                            } else {
                                load_scalar_gpr(inst.a, leaf.type, kRax);
                                bool zext =
                                    (leaf.type->kind == IrTypeNode::Int && leaf.type->bits == 1);
                                bool sext = false;
                                for (const auto k : fn.callee.result_attributes.kinds) {
                                    if (k == Attribute::ZeroExt) {
                                        zext = true;
                                    }
                                    if (k == Attribute::SignExt) {
                                        sext = true;
                                    }
                                }
                                if (zext) {
                                    if (leaf.type->bits == 1) {
                                        a.AndR64Imm32(kRax, 1);
                                    } else if (leaf.type->bits == 8) {
                                        a.MovzxR64R8(kRax, kRax);
                                    } else if (leaf.type->bits == 16) {
                                        a.MovzxR64R16(kRax, kRax);
                                    }
                                } else if (sext) {
                                    if (leaf.type->bits == 8) {
                                        a.MovsxR64R8(kRax, kRax);
                                    } else if (leaf.type->bits == 16) {
                                        a.MovsxR64R16(kRax, kRax);
                                    }
                                }
                            }
                        } else {
                            const auto& fv = fn.vals[DecodeIdx(inst.a)];
                            for (const auto& leaf : ret_plan.leaves) {
                                const int32_t d = -fv.rbp_off + static_cast<int32_t>(leaf.offset);
                                if (leaf.is_fp) {
                                    if (leaf.reg_idx < 2) {
                                        if (fv.kind == ValKind::kPoison) {
                                            a.XorR32R32(kR10, kR10);
                                            a.MovXmmGpr(leaf.type->kind == IrTypeNode::Double,
                                                          kRetFp[leaf.reg_idx], kR10);
                                        } else {
                                            a.MovfpLoad(leaf.type->kind == IrTypeNode::Double,
                                                         kRetFp[leaf.reg_idx], kRbp, d);
                                        }
                                    }
                                } else {
                                    const Reg dst = kRetInt[leaf.reg_idx];
                                    if (fv.kind == ValKind::kPoison) {
                                        a.XorR32R32(dst, dst);
                                    } else {
                                        a.LoadMem(val_bytes(leaf.type), dst, kRbp, d);
                                        if (leaf.type->kind == IrTypeNode::Int &&
                                            leaf.type->bits == 1) {
                                            a.AndR64Imm32(dst, 1);
                                        }
                                    }
                                }
                            }
                            // Push x87 return leaves in reverse order (reg_idx 3 -> ST(1),
                            // then reg_idx 2 -> ST(0)) to match LLVM RetCC_X86_64_C.
                            for (auto it = ret_plan.leaves.rbegin(); it != ret_plan.leaves.rend();
                                 ++it) {
                                if (it->is_fp && it->reg_idx >= 2) {
                                    if (fv.kind == ValKind::kPoison) {
                                        a.X87Fldz();
                                    } else {
                                        const int32_t d =
                                            -fv.rbp_off + static_cast<int32_t>(it->offset);
                                        a.X87Fld(it->type->kind == IrTypeNode::Double, kRbp, d);
                                    }
                                }
                            }
                        }
                    }
                    a.Jmp(epilogue_label);
                    break;
                }
                case InstKind::kRetVoid: {
                    if (fn.callee.sret) {
                        // Return sret pointer in RAX (matches Win64 & SysV sret ABI).
                        a.LoadMem(8, kRax, kRbp, -fn.vals[fn.param_vals[0]].rbp_off);
                    }
                    a.Jmp(epilogue_label);
                    break;
                }
                case InstKind::kUnreachable: {
                    a.Ud2();
                    break;
                }
                }
                const uint32_t inst_end_off = static_cast<uint32_t>(a.Code().size());
                if (debug_lines_ && fn.has_debug && !fn.is_artificial && inst.dbg_line > 0 &&
                    inst_end_off > inst_start_off) {
                    if (fn_lines.empty() || fn_lines.back().line != inst.dbg_line ||
                        fn_lines.back().col != inst.dbg_col) {
                        if (!fn_lines.empty() && fn_lines.back().offset == inst_start_off) {
                            fn_lines.back().line = inst.dbg_line;
                            fn_lines.back().col = inst.dbg_col;
                        } else {
                            fn_lines.push_back(
                                DbgLineEntry{inst_start_off, inst.dbg_line, inst.dbg_col});
                        }
                    }
                }
            }
        }

        // 4. Emit epilogue
        a.Bind(epilogue_label);
        a.MovR64R64(kRsp, kRbp);
        if (is_windows_) {
            a.Pop(kRsi);
            a.Pop(kRdi);
        }
        a.Pop(kRbp);
        a.Ret();

        a.FinalizeLabels();

        // 5. Place each function into its own `.text$<name>` section (COMDAT with SELECT_ANY for
        //    LinkOnceOdr or SELECT_NODUPLICATES otherwise on Windows COFF; SHT_GROUP COMDAT for
        //    LinkOnceOdr or standalone `.text.<name>` for `--gc-sections` on ELF64).
        const bool is_linkonce = fn.linkage == ObjLinkage::kLinkOnceOdr;
        const bool placed_comdat = is_windows_ || is_linkonce;
        const uint8_t coff_sel = is_linkonce ? 2U : 1U;
        const uint32_t placed_sec = obj_.AddSection(
            ".text$" + fn.name, ObjSectionKind::kText, 16, placed_comdat,
            placed_comdat ? fn.name : std::string{}, 0, is_windows_ ? coff_sel : 0U);
        const auto placed_size = static_cast<uint32_t>(a.Code().size());
        obj_.sections[placed_sec].data = std::move(a.Code());
        obj_.sections[placed_sec].relocs = std::move(a.Relocs());
        obj_.AddSymbol(fn.name, placed_sec, 0, placed_size, fn.linkage, true);
        if (is_windows_) {
            AddWin64Pdata(fn.name, placed_size, placed_sec, true);
        }
        if (debug_lines_ && fn.has_debug && placed_size > 0) {
            dbg_funcs_.push_back(DbgFuncRecord{fn.name, fn.dbg_name, fn.linkage, placed_sec,
                                               placed_size, fn.dbg_file_idx, placed_comdat,
                                               fn.is_artificial, std::move(fn_lines)});
        }
    }

}  // namespace crux::x64
