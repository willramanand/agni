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

unsigned FunctionEncoder::ValBytes(IrType t) {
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
}

void FunctionEncoder::LoadI128(Ref r, Reg dst_lo, Reg dst_hi) {
            if (!IsFnRef(r)) {
                Unsupported("unexpected non-fn ref for i128");
            }
            const auto& fv = function_.vals[DecodeIdx(r)];
            if (fv.kind == ValKind::kImmInt) {
                assembler_.MovImm64(dst_lo, fv.imm);
                assembler_.MovImm64(dst_hi, fv.imm_hi);
                return;
            }
            if (fv.kind == ValKind::kPoison) {
                assembler_.XorR32R32(dst_lo, dst_lo);
                assembler_.XorR32R32(dst_hi, dst_hi);
                return;
            }
            if (fv.kind == ValKind::kSlot) {
                assembler_.LoadMem(8, dst_lo, kRbp, -fv.rbp_off);
                assembler_.LoadMem(8, dst_hi, kRbp, -fv.rbp_off + 8);
                return;
            }
            Unsupported("unexpected ValKind for i128");
}

void FunctionEncoder::StoreSlotI128(uint32_t v_idx, Reg src_lo, Reg src_hi) {
            const auto& fv = function_.vals[v_idx];
            assembler_.StoreMem(8, kRbp, -fv.rbp_off, src_lo);
            assembler_.StoreMem(8, kRbp, -fv.rbp_off + 8, src_hi);
}

void FunctionEncoder::EmitSymAddr(Reg dst, const std::string& sym, int64_t addend) {
            if (!environment_.is_windows && !environment_.local_symbols.contains(sym)) {
                assembler_.MovGotSym(dst, sym, addend);
            } else {
                assembler_.LeaRipSym(dst, sym, addend);
            }
}

void FunctionEncoder::LoadScalarGpr(Ref r, IrType t, Reg dst) {
            if (t->kind == IrTypeNode::Int && t->bits > 64) {
                Unsupported("integer width > 64 in load_scalar_gpr");
            }
            if (IsModRef(r)) {
                const auto& mv = environment_.module_values[DecodeIdx(r)];
                if (mv.kind == ModVal::kNullPtr) {
                    assembler_.XorR32R32(dst, dst);
                } else {
                    EmitSymAddr(dst, mv.symbol, 0);
                }
                return;
            }
            const auto& fv = function_.vals[DecodeIdx(r)];
            switch (fv.kind) {
            case ValKind::kImmInt:
                assembler_.MovImm64(dst, fv.imm);
                return;
            case ValKind::kPoison:
                assembler_.XorR32R32(dst, dst);
                return;
            case ValKind::kAllocaPtr:
                assembler_.LeaMem(dst, kRbp, -fv.rbp_off);
                return;
            case ValKind::kGlobalAddr:
                EmitSymAddr(dst, fv.sym, fv.addend);
                return;
            case ValKind::kSlot:
                assembler_.LoadMem(ValBytes(t), dst, kRbp, -fv.rbp_off);
                return;
            case ValKind::kImmFloat:
                assembler_.MovImm64(dst, fv.imm);
                return;
            }
}

void FunctionEncoder::LoadFpXmm(Ref r, bool is_f64, Xmm dst, Reg scratch_gpr) {
            if (IsFnRef(r)) {
                const auto& fv = function_.vals[DecodeIdx(r)];
                if (fv.kind == ValKind::kImmFloat) {
                    assembler_.MovImm64(scratch_gpr, fv.imm);
                    assembler_.MovXmmGpr(is_f64, dst, scratch_gpr);
                    return;
                }
                if (fv.kind == ValKind::kPoison) {
                    assembler_.XorR32R32(scratch_gpr, scratch_gpr);
                    assembler_.MovXmmGpr(is_f64, dst, scratch_gpr);
                    return;
                }
                if (fv.kind == ValKind::kSlot) {
                    assembler_.MovfpLoad(is_f64, dst, kRbp, -fv.rbp_off);
                    return;
                }
            }
            Unsupported("unexpected fp operand kind");
}

void FunctionEncoder::StoreSlotGpr(uint32_t v_idx, IrType t, Reg src) {
            const auto& fv = function_.vals[v_idx];
            assembler_.StoreMem(ValBytes(t), kRbp, -fv.rbp_off, src);
}

void FunctionEncoder::StoreSlotFp(uint32_t v_idx, bool is_f64, Xmm src) {
            const auto& fv = function_.vals[v_idx];
            assembler_.MovfpStore(is_f64, kRbp, -fv.rbp_off, src);
}

// Copy `n` bytes from [src_ptr] to [dst_ptr] (clobbers RDI, RSI, RCX, RAX).
void FunctionEncoder::EmitCopyBytes(Reg dst_ptr, Reg src_ptr, uint64_t n) {
            if (n == 0) {
                return;
            }
            if (n <= 64) {
                uint64_t off = 0;
                while (off + 8 <= n) {
                    assembler_.LoadMem(8, kRax, src_ptr, static_cast<int32_t>(off));
                    assembler_.StoreMem(8, dst_ptr, static_cast<int32_t>(off), kRax);
                    off += 8;
                }
                if (off + 4 <= n) {
                    assembler_.LoadMem(4, kRax, src_ptr, static_cast<int32_t>(off));
                    assembler_.StoreMem(4, dst_ptr, static_cast<int32_t>(off), kRax);
                    off += 4;
                }
                if (off + 2 <= n) {
                    assembler_.LoadMem(2, kRax, src_ptr, static_cast<int32_t>(off));
                    assembler_.StoreMem(2, dst_ptr, static_cast<int32_t>(off), kRax);
                    off += 2;
                }
                if (off + 1 <= n) {
                    assembler_.LoadMem(1, kRax, src_ptr, static_cast<int32_t>(off));
                    assembler_.StoreMem(1, dst_ptr, static_cast<int32_t>(off), kRax);
                }
                return;
            }
            if (dst_ptr == kRsi && src_ptr == kRdi) {
                assembler_.MovR64R64(kR10, src_ptr);
                assembler_.MovR64R64(kRdi, dst_ptr);
                assembler_.MovR64R64(kRsi, kR10);
            } else if (dst_ptr == kRsi) {
                assembler_.MovR64R64(kRdi, dst_ptr);
                assembler_.MovR64R64(kRsi, src_ptr);
            } else {
                assembler_.MovR64R64(kRsi, src_ptr);
                assembler_.MovR64R64(kRdi, dst_ptr);
            }
            assembler_.MovImm64(kRcx, n);
            assembler_.Cld();
            assembler_.RepMovsb();
}

// Zero `n` bytes at [dst_ptr] (clobbers RDI, RCX, RAX).
void FunctionEncoder::EmitZeroBytes(Reg dst_ptr, uint64_t n) {
            if (n == 0) {
                return;
            }
            assembler_.XorR32R32(kRax, kRax);
            if (n <= 64) {
                uint64_t off = 0;
                while (off + 8 <= n) {
                    assembler_.StoreMem(8, dst_ptr, static_cast<int32_t>(off), kRax);
                    off += 8;
                }
                if (off + 4 <= n) {
                    assembler_.StoreMem(4, dst_ptr, static_cast<int32_t>(off), kRax);
                    off += 4;
                }
                if (off + 2 <= n) {
                    assembler_.StoreMem(2, dst_ptr, static_cast<int32_t>(off), kRax);
                    off += 2;
                }
                if (off + 1 <= n) {
                    assembler_.StoreMem(1, dst_ptr, static_cast<int32_t>(off), kRax);
                }
                return;
            }
            assembler_.MovR64R64(kRdi, dst_ptr);
            assembler_.MovImm64(kRcx, n);
            assembler_.Cld();
            assembler_.RepStosb();
}

// Copy arbitrary value `src` of type `t` into memory at `[dst_base + dst_disp]`.
void FunctionEncoder::StoreValToMem(Ref src, IrType t, Reg dst_base, int32_t dst_disp) {
            if (IsFpType(t)) {
                LoadFpXmm(src, t->kind == IrTypeNode::Double, kXmm0, kRax);
                assembler_.MovfpStore(t->kind == IrTypeNode::Double, dst_base, dst_disp, kXmm0);
                return;
            }
            if (IsI128(t)) {
                LoadI128(src, kRax, kRdx);
                assembler_.StoreMem(8, dst_base, dst_disp, kRax);
                assembler_.StoreMem(8, dst_base, dst_disp + 8, kRdx);
                return;
            }
            if (IsScalarType(t)) {
                LoadScalarGpr(src, t, kRax);
                assembler_.StoreMem(ValBytes(t), dst_base, dst_disp, kRax);
                return;
            }
            const uint64_t sz = environment_.types.alloc_size(t);
            if (sz == 0) {
                return;
            }
            if (IsFnRef(src) && function_.vals[DecodeIdx(src)].kind == ValKind::kPoison) {
                assembler_.LeaMem(kR10, dst_base, dst_disp);
                EmitZeroBytes(kR10, sz);
                return;
            }
            if (!IsFnRef(src) || function_.vals[DecodeIdx(src)].kind != ValKind::kSlot) {
                Unsupported("unsupported aggregate source ref");
            }
            const int32_t src_off = function_.vals[DecodeIdx(src)].rbp_off;
            assembler_.LeaMem(kR10, dst_base, dst_disp);
            assembler_.LeaMem(kR11, kRbp, -src_off);
            EmitCopyBytes(kR10, kR11, sz);
}

}  // namespace crux::x64
