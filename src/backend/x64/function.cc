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

using lowering::AtomicOrder;
using lowering::IrTypeNode;

void FunctionEncoder::EmitInstruction(const FastInst& inst, uint32_t bi) {
    switch (inst.kind) {
                case InstKind::kLoad: {
                    LoadScalarGpr(inst.a, environment_.types.ptr(), kR9);
                    if (IsFpType(inst.type)) {
                        const bool is_f64 = inst.type->kind == IrTypeNode::Double;
                        assembler_.MovfpLoad(is_f64, kXmm0, kR9, 0);
                        StoreSlotFp(inst.result, is_f64, kXmm0);
                    } else if (IsI128(inst.type)) {
                        assembler_.LoadMem(8, kRax, kR9, 0);
                        assembler_.LoadMem(8, kRdx, kR9, 8);
                        StoreSlotI128(inst.result, kRax, kRdx);
                    } else if (IsScalarType(inst.type)) {
                        assembler_.LoadMem(ValBytes(inst.type), kRax, kR9, 0);
                        StoreSlotGpr(inst.result, inst.type, kRax);
                    } else {
                        const uint64_t sz = environment_.types.alloc_size(inst.type);
                        assembler_.LeaMem(kR10, kRbp, -function_.vals[inst.result].rbp_off);
                        EmitCopyBytes(kR10, kR9, sz);
                    }
                    break;
                }
                case InstKind::kStore: {
                    LoadScalarGpr(inst.b, environment_.types.ptr(), kR9);
                    StoreValToMem(inst.a, inst.type, kR9, 0);
                    break;
                }
                case InstKind::kAtomicLoad: {
                    const unsigned b = ValBytes(inst.type);
                    LoadScalarGpr(inst.a, environment_.types.ptr(), kR9);
                    // On x86-64 TSO, naturally aligned MOV provides Acquire/SeqCst load semantics
                    // when paired with locked/XCHG SeqCst stores.
                    assembler_.LoadMem(b, kRax, kR9, 0);
                    StoreSlotGpr(inst.result, inst.type, kRax);
                    break;
                }
                case InstKind::kAtomicStore: {
                    const unsigned b = ValBytes(inst.type);
                    const auto order = static_cast<AtomicOrder>(inst.op);
                    LoadScalarGpr(inst.a, inst.type, kRax);
                    LoadScalarGpr(inst.b, environment_.types.ptr(), kR9);
                    if (order == AtomicOrder::SeqCst) {
                        assembler_.XchgMemR(b, kR9, 0, kRax); // implicitly locked full barrier
                    } else {
                        assembler_.StoreMem(b, kR9, 0, kRax);
                    }
                    break;
                }
case InstKind::kAtomicRmw: EmitAtomicRmw(inst); break;
                case InstKind::kCmpXchg: {
                    const unsigned b = ValBytes(inst.type2);
                    LoadScalarGpr(inst.a, environment_.types.ptr(), kR9);
                    LoadScalarGpr(inst.b, inst.type2, kRax);
                    LoadScalarGpr(inst.c, inst.type2, kRcx);
                    assembler_.LockCmpxchgMemR(b, kR9, 0, kRcx);
                    assembler_.Setcc(kCcE, kRdx);
                    const int32_t dst_off = function_.vals[inst.result].rbp_off;
                    const uint64_t ok_off = PhysicalFieldOffset(environment_.types, inst.type, 1);
                    assembler_.StoreMem(b, kRbp, -dst_off, kRax);
                    assembler_.StoreMem(1, kRbp, -dst_off + static_cast<int32_t>(ok_off), kRdx);
                    break;
                }
                case InstKind::kFence: {
                    const bool single_thread = inst.target1 != 0;
                    const auto order = static_cast<AtomicOrder>(inst.op);
                    if (!single_thread && order == AtomicOrder::SeqCst) {
                        assembler_.Mfence();
                    }
                    break;
                }
case InstKind::kGep: EmitGep(inst); break;
case InstKind::kICmp: EmitICmp(inst); break;
case InstKind::kFCmp: EmitFCmp(inst); break;
                case InstKind::kSelect: {
                    LoadScalarGpr(inst.a, environment_.types.i1(), kRax);
                    const uint32_t take_b = assembler_.NewLabel(), done = assembler_.NewLabel();
                    assembler_.TestR8Imm8(kRax, 1);
                    assembler_.Jcc(kCcE, take_b);
                    StoreValToMem(inst.b, inst.type, kRbp, -function_.vals[inst.result].rbp_off);
                    assembler_.Jmp(done);
                    assembler_.Bind(take_b);
                    StoreValToMem(inst.c, inst.type, kRbp, -function_.vals[inst.result].rbp_off);
                    assembler_.Bind(done);
                    break;
                }
case InstKind::kBinary: EmitBinary(inst); break;
                case InstKind::kFNeg: {
                    const bool is_f64 = inst.type->kind == IrTypeNode::Double;
                    const unsigned b = is_f64 ? 8U : 4U;
                    LoadScalarGpr(inst.a, inst.type, kRax);
                    assembler_.MovImm64(kRcx, is_f64 ? 0x8000000000000000ULL : 0x80000000ULL);
                    assembler_.XorRr(b, kRax, kRcx);
                    StoreSlotGpr(inst.result, inst.type, kRax);
                    break;
                }
case InstKind::kCast: EmitCast(inst); break;
                case InstKind::kExtract: {
                    const uint64_t foff = PhysicalFieldOffset(environment_.types, inst.type2, inst.op);
                    const uint64_t fsz = environment_.types.alloc_size(inst.type);
                    if (fsz == 0) {
                        break;
                    }
                    const auto& agg_v = function_.vals[DecodeIdx(inst.a)];
                    if (agg_v.kind == ValKind::kPoison) {
                        assembler_.LeaMem(kR10, kRbp, -function_.vals[inst.result].rbp_off);
                        EmitZeroBytes(kR10, fsz);
                    } else {
                        assembler_.LeaMem(kR10, kRbp, -function_.vals[inst.result].rbp_off);
                        assembler_.LeaMem(kR11, kRbp, -agg_v.rbp_off + static_cast<int32_t>(foff));
                        EmitCopyBytes(kR10, kR11, fsz);
                    }
                    break;
                }
                case InstKind::kInsert: {
                    const uint64_t agg_sz = environment_.types.alloc_size(inst.type);
                    const int32_t dst_off = function_.vals[inst.result].rbp_off;
                    const auto& agg_v = function_.vals[DecodeIdx(inst.a)];
                    if (agg_v.kind == ValKind::kPoison) {
                        assembler_.LeaMem(kR10, kRbp, -dst_off);
                        EmitZeroBytes(kR10, agg_sz);
                    } else if (agg_sz > 0) {
                        assembler_.LeaMem(kR10, kRbp, -dst_off);
                        assembler_.LeaMem(kR11, kRbp, -agg_v.rbp_off);
                        EmitCopyBytes(kR10, kR11, agg_sz);
                    }
                    const uint64_t foff = PhysicalFieldOffset(environment_.types, inst.type, inst.op);
                    StoreValToMem(inst.c, inst.type2, kRbp,
                                     -dst_off + static_cast<int32_t>(foff));
                    break;
                }
                case InstKind::kCall: {
                    const std::string sym = lowering::symbol_of(inst.callee);
                    if (sym.starts_with("llvm.")) {
                        EmitIntrinsic(inst);
                    } else {
                        EmitCall(inst, false);
                    }
                    break;
                }
                case InstKind::kCallIndirect: {
                    EmitCall(inst, true);
                    break;
                }
                case InstKind::kBr: {
                    EmitPhiCopies(bi, inst.target1);
                    if (inst.target1 != bi + 1) {
                        assembler_.Jmp(block_labels_[inst.target1]);
                    }
                    break;
                }
                case InstKind::kCondBr: {
                    LoadScalarGpr(inst.a, environment_.types.i1(), kRax);
                    assembler_.TestR8Imm8(kRax, 1);
                    const bool yes_phi = HasPhiCopies(bi, inst.target1);
                    const bool no_phi = HasPhiCopies(bi, inst.target2);
                    if (!yes_phi && !no_phi) {
                        assembler_.Jcc(kCcNe, block_labels_[inst.target1]);
                        if (inst.target2 != bi + 1) {
                            assembler_.Jmp(block_labels_[inst.target2]);
                        }
                    } else {
                        const uint32_t no_tramp = assembler_.NewLabel();
                        assembler_.Jcc(kCcE, no_tramp);
                        EmitPhiCopies(bi, inst.target1);
                        assembler_.Jmp(block_labels_[inst.target1]);
                        assembler_.Bind(no_tramp);
                        EmitPhiCopies(bi, inst.target2);
                        if (inst.target2 != bi + 1) {
                            assembler_.Jmp(block_labels_[inst.target2]);
                        }
                    }
                    break;
                }
case InstKind::kSwitch: EmitSwitch(inst, bi); break;
case InstKind::kRet: EmitRet(inst); break;
                case InstKind::kRetVoid: {
                    if (function_.callee.sret) {
                        // Return sret pointer in RAX (matches Win64 & SysV sret ABI).
                        assembler_.LoadMem(8, kRax, kRbp, -function_.vals[function_.param_vals[0]].rbp_off);
                    }
                    assembler_.Jmp(epilogue_label_);
                    break;
                }
                case InstKind::kUnreachable: {
                    assembler_.Ud2();
                    break;
                }
}
}

EncodedFunction FunctionEncoder::Encode() {
    const auto frame_size = PlanFrame();
    EmitPrologue(frame_size);
        // Allocate assembler labels for every basic block
        block_labels_.resize(function_.blocks.size());
        for (size_t b = 0; b < function_.blocks.size(); ++b) {
            block_labels_[b] = assembler_.NewLabel();
        }

        epilogue_label_ = assembler_.NewLabel();
        return_plan_ = PlanReturnAbi(environment_.types, function_.callee);
        // 3. Emit each basic block (collecting --debug=lines entries if enabled)
        std::vector<DbgLineEntry> fn_lines;
        if (environment_.debug_lines && function_.has_debug) {
            if (function_.is_artificial) {
                fn_lines.push_back(DbgLineEntry{0U, 0U, 0U});
            } else if (function_.dbg_line > 0) {
                fn_lines.push_back(DbgLineEntry{0U, function_.dbg_line, 1U});
            }
        }
        for (uint32_t bi = 0; bi < static_cast<uint32_t>(function_.blocks.size()); ++bi) {
            assembler_.Bind(block_labels_[bi]);
            const auto& blk = function_.blocks[bi];
            for (const auto& inst : blk.insts) {
                const uint32_t inst_start_off = static_cast<uint32_t>(assembler_.Code().size());
    EmitInstruction(inst, bi);
                const uint32_t inst_end_off = static_cast<uint32_t>(assembler_.Code().size());
                if (environment_.debug_lines && function_.has_debug && !function_.is_artificial && inst.dbg_line > 0 &&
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
        assembler_.Bind(epilogue_label_);
        assembler_.MovR64R64(kRsp, kRbp);
        if (environment_.is_windows) {
            assembler_.Pop(kRsi);
            assembler_.Pop(kRdi);
        }
        assembler_.Pop(kRbp);
        assembler_.Ret();

        assembler_.FinalizeLabels();

    return {std::move(assembler_.Code()), std::move(assembler_.Relocs()), std::move(fn_lines)};
}

EncodedFunction EncodeFunction(FastFunc& fn, FunctionEnvironment environment) {
    return FunctionEncoder(fn, environment).Encode();
}

}  // namespace crux::x64
