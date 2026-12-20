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
#include "backend/x64/intrinsics.h"
#include <cmath>

namespace crux::x64 {

using lowering::IrType;

// Helper to emit an intrinsic call
void FunctionEncoder::EmitIntrinsic(const FastInst& inst) {
            const std::string sym = lowering::symbol_of(inst.callee);
            if (sym == "llvm.memcpy.p0.p0.i64") {
                LoadScalarGpr(inst.args[0], environment_.types.ptr(), kRdi);
                LoadScalarGpr(inst.args[1], environment_.types.ptr(), kRsi);
                LoadScalarGpr(inst.args[2], environment_.types.i64(), kRcx);
                assembler_.Cld();
                assembler_.RepMovsb();
                return;
            }
            if (sym == "llvm.memset.p0.i64") {
                LoadScalarGpr(inst.args[0], environment_.types.ptr(), kRdi);
                LoadScalarGpr(inst.args[1], environment_.types.i8(), kRax);
                LoadScalarGpr(inst.args[2], environment_.types.i64(), kRcx);
                assembler_.Cld();
                assembler_.RepStosb();
                return;
            }
            if (sym == "llvm.memmove.p0.p0.i64") {
                LoadScalarGpr(inst.args[0], environment_.types.ptr(), kRdi);
                LoadScalarGpr(inst.args[1], environment_.types.ptr(), kRsi);
                LoadScalarGpr(inst.args[2], environment_.types.i64(), kRcx);
                const uint32_t fwd = assembler_.NewLabel();
                const uint32_t done = assembler_.NewLabel();
                assembler_.TestRr(8, kRcx, kRcx);
                assembler_.Jcc(kCcE, done);
                assembler_.CmpRr(8, kRdi, kRsi);
                assembler_.Jcc(kCcBe, fwd);
                // backward copy: rdi += rcx - 1; rsi += rcx - 1; std; rep movsb; cld
                assembler_.AddRr(8, kRdi, kRcx);
                assembler_.SubR64Imm32(kRdi, 1);
                assembler_.AddRr(8, kRsi, kRcx);
                assembler_.SubR64Imm32(kRsi, 1);
                assembler_.Std();
                assembler_.RepMovsb();
                assembler_.Cld();
                assembler_.Jmp(done);
                assembler_.Bind(fwd);
                assembler_.Cld();
                assembler_.RepMovsb();
                assembler_.Bind(done);
                return;
            }
            if (sym == "llvm.x86.sse2.pause") {
                assembler_.Pause();
                return;
            }
            if (IsSupportedOverflowIntrinsic(sym)) {
                const IrType elem_ty = inst.callee.params[0];
                const int32_t dst_off = function_.vals[inst.result].rbp_off;
                const uint64_t ov_off = PhysicalFieldOffset(environment_.types, inst.type, 1);
                if (IsI128(elem_ty)) {
                    if (sym.starts_with("llvm.sadd.") || sym.starts_with("llvm.uadd.")) {
                        const bool is_signed = sym.starts_with("llvm.sadd.");
                        LoadI128(inst.args[0], kRax, kRdx);
                        LoadI128(inst.args[1], kRcx, kR8);
                        assembler_.AddRr(8, kRax, kRcx);
                        assembler_.AdcR64R64(kRdx, kR8);
                        assembler_.Setcc(is_signed ? kCcO : kCcB, kR9);
                        assembler_.StoreMem(8, kRbp, -dst_off, kRax);
                        assembler_.StoreMem(8, kRbp, -dst_off + 8, kRdx);
                        assembler_.StoreMem(1, kRbp, -dst_off + static_cast<int32_t>(ov_off), kR9);
                        return;
                    }
                    if (sym.starts_with("llvm.ssub.") || sym.starts_with("llvm.usub.")) {
                        const bool is_signed = sym.starts_with("llvm.ssub.");
                        LoadI128(inst.args[0], kRax, kRdx);
                        LoadI128(inst.args[1], kRcx, kR8);
                        assembler_.SubRr(8, kRax, kRcx);
                        assembler_.SbbR64R64(kRdx, kR8);
                        assembler_.Setcc(is_signed ? kCcO : kCcB, kR9);
                        assembler_.StoreMem(8, kRbp, -dst_off, kRax);
                        assembler_.StoreMem(8, kRbp, -dst_off + 8, kRdx);
                        assembler_.StoreMem(1, kRbp, -dst_off + static_cast<int32_t>(ov_off), kR9);
                        return;
                    }
                    if (sym.starts_with("llvm.umul.") || sym.starts_with("llvm.smul.")) {
                        const bool is_signed = sym.starts_with("llvm.smul.");
                        LoadI128(inst.args[0], kR8, kR9);   // a_lo, a_hi
                        LoadI128(inst.args[1], kR10, kR11); // b_lo, b_hi
                        if (is_signed) {
                            // Save neg_res = (a_hi ^ b_hi) < 0 in dst ov byte temporarily.
                            assembler_.MovR64R64(kRax, kR9);
                            assembler_.XorRr(8, kRax, kR11);
                            assembler_.TestRr(8, kRax, kRax);
                            assembler_.Setcc(kCcS, kRax);
                            assembler_.StoreMem(1, kRbp, -dst_off + static_cast<int32_t>(ov_off), kRax);
                            // |a|
                            const uint32_t a_pos = assembler_.NewLabel();
                            assembler_.TestRr(8, kR9, kR9);
                            assembler_.Jcc(kCcNs, a_pos);
                            assembler_.XorR32R32(kRax, kRax);
                            assembler_.NotR(8, kR8);
                            assembler_.NotR(8, kR9);
                            assembler_.AddR64Imm32(kR8, 1);
                            assembler_.AdcR64R64(kR9, kRax);
                            assembler_.Bind(a_pos);
                            // |b|
                            const uint32_t b_pos = assembler_.NewLabel();
                            assembler_.TestRr(8, kR11, kR11);
                            assembler_.Jcc(kCcNs, b_pos);
                            assembler_.XorR32R32(kRax, kRax);
                            assembler_.NotR(8, kR10);
                            assembler_.NotR(8, kR11);
                            assembler_.AddR64Imm32(kR10, 1);
                            assembler_.AdcR64R64(kR11, kRax);
                            assembler_.Bind(b_pos);
                        }
                        // Unsigned 128x128 -> (RAX = u_lo, RDX = u_hi), RDI = uov
                        assembler_.TestRr(8, kR9, kR9);
                        assembler_.Setcc(kCcNe, kRdi);
                        assembler_.TestRr(8, kR11, kR11);
                        assembler_.Setcc(kCcNe, kRsi);
                        assembler_.AndRr(1, kRdi, kRsi);
                        // a_hi * b_lo
                        assembler_.MovR64R64(kRax, kR9);
                        assembler_.MulR(8, kR10);
                        assembler_.Setcc(kCcB, kRsi);
                        assembler_.OrRr(1, kRdi, kRsi);
                        assembler_.MovR64R64(kRcx, kRax);
                        // a_lo * b_hi
                        assembler_.MovR64R64(kRax, kR8);
                        assembler_.MulR(8, kR11);
                        assembler_.Setcc(kCcB, kRsi);
                        assembler_.OrRr(1, kRdi, kRsi);
                        assembler_.AddRr(8, kRcx, kRax);
                        assembler_.Setcc(kCcB, kRsi);
                        assembler_.OrRr(1, kRdi, kRsi);
                        // a_lo * b_lo
                        assembler_.MovR64R64(kRax, kR8);
                        assembler_.MulR(8, kR10);
                        assembler_.AddRr(8, kRdx, kRcx);
                        assembler_.Setcc(kCcB, kRsi);
                        assembler_.OrRr(1, kRdi, kRsi);

                        if (is_signed) {
                            const uint32_t is_neg = assembler_.NewLabel(), done_mul = assembler_.NewLabel();
                            assembler_.LoadMem(1, kRcx, kRbp, -dst_off + static_cast<int32_t>(ov_off));
                            assembler_.TestR8Imm8(kRcx, 1);
                            assembler_.Jcc(kCcNe, is_neg);
                            // Non-negative product: overflow if uov || (u_hi < 0)
                            assembler_.TestRr(8, kRdx, kRdx);
                            assembler_.Setcc(kCcS, kRsi);
                            assembler_.OrRr(1, kRdi, kRsi);
                            assembler_.Jmp(done_mul);
                            assembler_.Bind(is_neg);
                            // Negate (RAX, RDX); overflow if uov || (neg != 0 && neg_hi >= 0)
                            assembler_.XorR32R32(kRcx, kRcx);
                            assembler_.NotR(8, kRax);
                            assembler_.NotR(8, kRdx);
                            assembler_.AddR64Imm32(kRax, 1);
                            assembler_.AdcR64R64(kRdx, kRcx);
                            assembler_.MovR64R64(kR8, kRax);
                            assembler_.OrRr(8, kR8, kRdx);
                            assembler_.Setcc(kCcNe, kRsi);
                            assembler_.TestRr(8, kRdx, kRdx);
                            assembler_.Setcc(kCcNs, kRcx);
                            assembler_.AndRr(1, kRcx, kRsi);
                            assembler_.OrRr(1, kRdi, kRcx);
                            assembler_.Bind(done_mul);
                        }
                        assembler_.StoreMem(8, kRbp, -dst_off, kRax);
                        assembler_.StoreMem(8, kRbp, -dst_off + 8, kRdx);
                        assembler_.StoreMem(1, kRbp, -dst_off + static_cast<int32_t>(ov_off), kRdi);
                        return;
                    }
                }
                const unsigned b = ValBytes(elem_ty);
                LoadScalarGpr(inst.args[0], elem_ty, kRax);
                LoadScalarGpr(inst.args[1], elem_ty, kRcx);
                if (sym.starts_with("llvm.sadd.")) {
                    assembler_.AddRr(b, kRax, kRcx);
                    assembler_.Setcc(kCcO, kRdx);
                } else if (sym.starts_with("llvm.uadd.")) {
                    assembler_.AddRr(b, kRax, kRcx);
                    assembler_.Setcc(kCcB, kRdx);
                } else if (sym.starts_with("llvm.ssub.")) {
                    assembler_.SubRr(b, kRax, kRcx);
                    assembler_.Setcc(kCcO, kRdx);
                } else if (sym.starts_with("llvm.usub.")) {
                    assembler_.SubRr(b, kRax, kRcx);
                    assembler_.Setcc(kCcB, kRdx);
                } else if (sym.starts_with("llvm.smul.")) {
                    assembler_.ImulRr(b, kRax, kRcx);
                    assembler_.Setcc(kCcO, kRdx);
                } else if (sym.starts_with("llvm.umul.")) {
                    assembler_.MulR(b, kRcx);
                    assembler_.Setcc(kCcB, kRdx);
                }
                assembler_.StoreMem(b, kRbp, -dst_off, kRax);
                assembler_.StoreMem(1, kRbp, -dst_off + static_cast<int32_t>(ov_off), kRdx);
                return;
            }
            if (sym == "llvm.fabs.f32") {
                LoadScalarGpr(inst.args[0], environment_.types.f32(), kRax);
                assembler_.MovImm64(kRcx, 0x7FFFFFFFULL);
                assembler_.AndRr(4, kRax, kRcx);
                StoreSlotGpr(inst.result, environment_.types.f32(), kRax);
                return;
            }
            if (sym == "llvm.fabs.f64") {
                LoadScalarGpr(inst.args[0], environment_.types.f64(), kRax);
                assembler_.MovImm64(kRcx, 0x7FFFFFFFFFFFFFFFULL);
                assembler_.AndRr(8, kRax, kRcx);
                StoreSlotGpr(inst.result, environment_.types.f64(), kRax);
                return;
            }
            if (sym == "llvm.sqrt.f32" || sym == "llvm.sqrt.f64") {
                const bool is_f64 = sym == "llvm.sqrt.f64";
                LoadFpXmm(inst.args[0], is_f64, kXmm0, kRax);
                assembler_.FpBinop(is_f64, 0x51U, kXmm0, kXmm0);
                StoreSlotFp(inst.result, is_f64, kXmm0);
                return;
            }
            if (sym == "llvm.copysign.f32" || sym == "llvm.copysign.f64") {
                const bool is_f64 = sym == "llvm.copysign.f64";
                const unsigned b = is_f64 ? 8U : 4U;
                LoadScalarGpr(inst.args[0], inst.type, kRax);
                LoadScalarGpr(inst.args[1], inst.type, kRcx);
                assembler_.MovImm64(kRdx, is_f64 ? 0x7FFFFFFFFFFFFFFFULL : 0x7FFFFFFFULL);
                assembler_.AndRr(b, kRax, kRdx);
                assembler_.MovImm64(kRdx, is_f64 ? 0x8000000000000000ULL : 0x80000000ULL);
                assembler_.AndRr(b, kRcx, kRdx);
                assembler_.OrRr(b, kRax, kRcx);
                StoreSlotGpr(inst.result, inst.type, kRax);
                return;
            }
            if (sym.starts_with("llvm.bswap.i")) {
                if (IsI128(inst.type)) {
                    LoadI128(inst.args[0], kRax, kRdx);
                    assembler_.BswapR(8, kRax);
                    assembler_.BswapR(8, kRdx);
                    StoreSlotI128(inst.result, kRdx, kRax);
                    return;
                }
                const unsigned b = ValBytes(inst.type);
                LoadScalarGpr(inst.args[0], inst.type, kRax);
                assembler_.BswapR(b, kRax);
                StoreSlotGpr(inst.result, inst.type, kRax);
                return;
            }
            if (sym.starts_with("llvm.ctlz.i")) {
                if (IsI128(inst.type)) {
                    LoadI128(inst.args[0], kR8, kR9);
                    const uint32_t hi_nz = assembler_.NewLabel(), lo_nz = assembler_.NewLabel(),
                                   done = assembler_.NewLabel();
                    assembler_.TestRr(8, kR9, kR9);
                    assembler_.Jcc(kCcNe, hi_nz);
                    assembler_.TestRr(8, kR8, kR8);
                    assembler_.Jcc(kCcNe, lo_nz);
                    assembler_.MovImm64(kRax, 128);
                    assembler_.Jmp(done);
                    assembler_.Bind(hi_nz);
                    assembler_.BsrR64R64(kRcx, kR9);
                    assembler_.MovImm64(kRax, 63);
                    assembler_.SubRr(8, kRax, kRcx);
                    assembler_.Jmp(done);
                    assembler_.Bind(lo_nz);
                    assembler_.BsrR64R64(kRcx, kR8);
                    assembler_.MovImm64(kRax, 127);
                    assembler_.SubRr(8, kRax, kRcx);
                    assembler_.Bind(done);
                    assembler_.XorR32R32(kRdx, kRdx);
                    StoreSlotI128(inst.result, kRax, kRdx);
                    return;
                }
                const unsigned bits = inst.type->bits;
                LoadScalarGpr(inst.args[0], inst.type, kRax);
                if (bits < 64) {
                    if (bits == 8) {
                        assembler_.MovzxR64R8(kRax, kRax);
                    } else if (bits == 16) {
                        assembler_.MovzxR64R16(kRax, kRax);
                    } else {
                        assembler_.MovR32R32(kRax, kRax);
                    }
                }
                const uint32_t nonz = assembler_.NewLabel(), done = assembler_.NewLabel();
                assembler_.TestRr(8, kRax, kRax);
                assembler_.Jcc(kCcNe, nonz);
                assembler_.MovImm64(kRax, bits);
                assembler_.Jmp(done);
                assembler_.Bind(nonz);
                assembler_.BsrR64R64(kRcx, kRax);
                assembler_.MovImm64(kRax, bits - 1);
                assembler_.SubRr(8, kRax, kRcx);
                assembler_.Bind(done);
                StoreSlotGpr(inst.result, inst.type, kRax);
                return;
            }
            if (sym.starts_with("llvm.cttz.i")) {
                if (IsI128(inst.type)) {
                    LoadI128(inst.args[0], kR8, kR9);
                    const uint32_t lo_nz = assembler_.NewLabel(), hi_nz = assembler_.NewLabel(),
                                   done = assembler_.NewLabel();
                    assembler_.TestRr(8, kR8, kR8);
                    assembler_.Jcc(kCcNe, lo_nz);
                    assembler_.TestRr(8, kR9, kR9);
                    assembler_.Jcc(kCcNe, hi_nz);
                    assembler_.MovImm64(kRax, 128);
                    assembler_.Jmp(done);
                    assembler_.Bind(lo_nz);
                    assembler_.BsfR64R64(kRax, kR8);
                    assembler_.Jmp(done);
                    assembler_.Bind(hi_nz);
                    assembler_.BsfR64R64(kRax, kR9);
                    assembler_.AddR64Imm32(kRax, 64);
                    assembler_.Bind(done);
                    assembler_.XorR32R32(kRdx, kRdx);
                    StoreSlotI128(inst.result, kRax, kRdx);
                    return;
                }
                const unsigned bits = inst.type->bits;
                LoadScalarGpr(inst.args[0], inst.type, kRax);
                if (bits < 64) {
                    if (bits == 8) {
                        assembler_.MovzxR64R8(kRax, kRax);
                    } else if (bits == 16) {
                        assembler_.MovzxR64R16(kRax, kRax);
                    } else {
                        assembler_.MovR32R32(kRax, kRax);
                    }
                }
                const uint32_t nonz = assembler_.NewLabel(), done = assembler_.NewLabel();
                assembler_.TestRr(8, kRax, kRax);
                assembler_.Jcc(kCcNe, nonz);
                assembler_.MovImm64(kRax, bits);
                assembler_.Jmp(done);
                assembler_.Bind(nonz);
                assembler_.BsfR64R64(kRax, kRax);
                assembler_.Bind(done);
                StoreSlotGpr(inst.result, inst.type, kRax);
                return;
            }
            if (sym.starts_with("llvm.ctpop.i")) {
                if (IsI128(inst.type)) {
                    LoadI128(inst.args[0], kRax, kR8);
                    assembler_.XorR32R32(kRcx, kRcx);
                    auto pop_loop = [&](Reg r) {
                        const uint32_t lp = assembler_.NewLabel(), dn = assembler_.NewLabel();
                        assembler_.Bind(lp);
                        assembler_.TestRr(8, r, r);
                        assembler_.Jcc(kCcE, dn);
                        assembler_.MovR64R64(kRdx, r);
                        assembler_.SubR64Imm32(kRdx, 1);
                        assembler_.AndRr(8, r, kRdx);
                        assembler_.AddR64Imm32(kRcx, 1);
                        assembler_.Jmp(lp);
                        assembler_.Bind(dn);
                    };
                    pop_loop(kRax);
                    pop_loop(kR8);
                    assembler_.XorR32R32(kRdx, kRdx);
                    StoreSlotI128(inst.result, kRcx, kRdx);
                    return;
                }
                const unsigned bits = inst.type->bits;
                LoadScalarGpr(inst.args[0], inst.type, kRax);
                if (bits == 8) {
                    assembler_.MovzxR64R8(kRax, kRax);
                } else if (bits == 16) {
                    assembler_.MovzxR64R16(kRax, kRax);
                } else if (bits == 32) {
                    assembler_.MovR32R32(kRax, kRax);
                }
                // Portable Kernighan bit-count loop (works on all x86_64 CPUs, zero ISA req).
                assembler_.XorR32R32(kRcx, kRcx);
                const uint32_t lp = assembler_.NewLabel(), dn = assembler_.NewLabel();
                assembler_.Bind(lp);
                assembler_.TestRr(8, kRax, kRax);
                assembler_.Jcc(kCcE, dn);
                assembler_.MovR64R64(kRdx, kRax);
                assembler_.SubR64Imm32(kRdx, 1);
                assembler_.AndRr(8, kRax, kRdx);
                assembler_.AddR64Imm32(kRcx, 1);
                assembler_.Jmp(lp);
                assembler_.Bind(dn);
                StoreSlotGpr(inst.result, inst.type, kRcx);
                return;
            }
            if (sym.starts_with("llvm.fshl.i") || sym.starts_with("llvm.fshr.i")) {
                const bool is_left = sym.starts_with("llvm.fshl.");
                if (IsI128(inst.type)) {
                    // fshl(hi, lo, s): (hi << (s%128)) | (lo >> (128 - s%128))
                    // fshr(hi, lo, s): (lo >> (s%128)) | (hi << (128 - s%128))
                    LoadI128(inst.args[2], kRcx, kRax); // shift in CL
                    assembler_.AndR64Imm32(kRcx, 127);
                    const uint32_t nonz = assembler_.NewLabel(), done = assembler_.NewLabel();
                    assembler_.TestRr(4, kRcx, kRcx);
                    assembler_.Jcc(kCcNe, nonz);
                    LoadI128(is_left ? inst.args[0] : inst.args[1], kRax, kRdx);
                    assembler_.Jmp(done);
                    assembler_.Bind(nonz);
                    // Save shift s in R11
                    assembler_.MovR64R64(kR11, kRcx);
                    auto shl128 = [&](Reg lo, Reg hi, Reg cnt_in_rcx) {
                        (void)cnt_in_rcx;
                        const uint32_t ge64 = assembler_.NewLabel(), sd = assembler_.NewLabel();
                        assembler_.TestR8Imm8(kRcx, 64);
                        assembler_.Jcc(kCcNe, ge64);
                        assembler_.ShldR64R64Cl(hi, lo);
                        assembler_.ShiftCl(8, 4 /* SHL */, lo);
                        assembler_.Jmp(sd);
                        assembler_.Bind(ge64);
                        assembler_.MovR64R64(hi, lo);
                        assembler_.ShiftCl(8, 4 /* SHL */, hi);
                        assembler_.XorR32R32(lo, lo);
                        assembler_.Bind(sd);
                    };
                    auto lshr128 = [&](Reg lo, Reg hi, Reg cnt_in_rcx) {
                        (void)cnt_in_rcx;
                        const uint32_t ge64 = assembler_.NewLabel(), sd = assembler_.NewLabel();
                        assembler_.TestR8Imm8(kRcx, 64);
                        assembler_.Jcc(kCcNe, ge64);
                        assembler_.ShrdR64R64Cl(lo, hi);
                        assembler_.ShiftCl(8, 5 /* SHR */, hi);
                        assembler_.Jmp(sd);
                        assembler_.Bind(ge64);
                        assembler_.MovR64R64(lo, hi);
                        assembler_.ShiftCl(8, 5 /* SHR */, lo);
                        assembler_.XorR32R32(hi, hi);
                        assembler_.Bind(sd);
                    };
                    if (is_left) {
                        LoadI128(inst.args[0], kR8, kR9);
                        shl128(kR8, kR9, kRcx);
                        assembler_.MovImm64(kRcx, 128);
                        assembler_.SubRr(4, kRcx, kR11);
                        LoadI128(inst.args[1], kRax, kRdx);
                        lshr128(kRax, kRdx, kRcx);
                        assembler_.OrRr(8, kRax, kR8);
                        assembler_.OrRr(8, kRdx, kR9);
                    } else {
                        LoadI128(inst.args[1], kR8, kR9);
                        lshr128(kR8, kR9, kRcx);
                        assembler_.MovImm64(kRcx, 128);
                        assembler_.SubRr(4, kRcx, kR11);
                        LoadI128(inst.args[0], kRax, kRdx);
                        shl128(kRax, kRdx, kRcx);
                        assembler_.OrRr(8, kRax, kR8);
                        assembler_.OrRr(8, kRdx, kR9);
                    }
                    assembler_.Bind(done);
                    StoreSlotI128(inst.result, kRax, kRdx);
                    return;
                }
                const unsigned bits = inst.type->bits;
                const unsigned b = ValBytes(inst.type);
                // fshl(hi, lo, s): ((hi << (s % W)) | (lo >> (W - s % W))) when s%W != 0 else hi
                // fshr(hi, lo, s): ((lo >> (s % W)) | (hi << (W - s % W))) when s%W != 0 else lo
                LoadScalarGpr(inst.args[0], inst.type, kR8);  // hi
                LoadScalarGpr(inst.args[1], inst.type, kR9);  // lo
                LoadScalarGpr(inst.args[2], inst.type, kRcx); // shift
                assembler_.AndR64Imm32(kRcx, static_cast<int32_t>(bits - 1));
                const uint32_t nonz = assembler_.NewLabel(), done = assembler_.NewLabel();
                assembler_.TestRr(4, kRcx, kRcx);
                assembler_.Jcc(kCcNe, nonz);
                assembler_.MovR64R64(kRax, is_left ? kR8 : kR9);
                assembler_.Jmp(done);
                assembler_.Bind(nonz);
                if (is_left) {
                    assembler_.MovR64R64(kRax, kR8);
                    assembler_.ShiftCl(b, 4 /* SHL */, kRax);
                    assembler_.MovImm64(kRdx, bits);
                    assembler_.SubRr(4, kRdx, kRcx);
                    assembler_.MovR64R64(kRcx, kRdx);
                    assembler_.MovR64R64(kRdx, kR9);
                    assembler_.ShiftCl(b, 5 /* SHR */, kRdx);
                    assembler_.OrRr(b, kRax, kRdx);
                } else {
                    assembler_.MovR64R64(kRax, kR9);
                    assembler_.ShiftCl(b, 5 /* SHR */, kRax);
                    assembler_.MovImm64(kRdx, bits);
                    assembler_.SubRr(4, kRdx, kRcx);
                    assembler_.MovR64R64(kRcx, kRdx);
                    assembler_.MovR64R64(kRdx, kR8);
                    assembler_.ShiftCl(b, 4 /* SHL */, kRdx);
                    assembler_.OrRr(b, kRax, kRdx);
                }
                assembler_.Bind(done);
                StoreSlotGpr(inst.result, inst.type, kRax);
                return;
            }
            if (sym.starts_with("llvm.abs.i")) {
                if (IsI128(inst.type)) {
                    LoadI128(inst.args[0], kRax, kRdx);
                    assembler_.TestRr(8, kRdx, kRdx);
                    const uint32_t done = assembler_.NewLabel();
                    assembler_.Jcc(kCcNs, done);
                    assembler_.XorR32R32(kRcx, kRcx);
                    assembler_.NegR(8, kRax);
                    assembler_.AdcR64R64(kRdx, kRcx);
                    assembler_.NegR(8, kRdx);
                    assembler_.Bind(done);
                    StoreSlotI128(inst.result, kRax, kRdx);
                } else {
                    const unsigned b = ValBytes(inst.type);
                    LoadScalarGpr(inst.args[0], inst.type, kRax);
                    assembler_.TestRr(b, kRax, kRax);
                    const uint32_t done = assembler_.NewLabel();
                    assembler_.Jcc(kCcNs, done);
                    assembler_.NegR(b, kRax);
                    assembler_.Bind(done);
                    StoreSlotGpr(inst.result, inst.type, kRax);
                }
                return;
            }
            Unsupported("unhandled intrinsic in emit: " + sym);
}

}  // namespace crux::x64
