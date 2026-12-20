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

using lowering::CastOp;
using lowering::IrType;
using lowering::IrTypeNode;

void FunctionEncoder::EmitCast(const FastInst& inst) {
                    const auto cop = static_cast<CastOp>(inst.op);
                    const IrType from = inst.type2;
                    const IrType to = inst.type;
                    switch (cop) {
                    case CastOp::Zext:
                        LoadScalarGpr(inst.a, from, kRax);
                        if (from->bits == 1) {
                            assembler_.AndR64Imm32(kRax, 1);
                        } else if (from->bits == 8) {
                            assembler_.MovzxR64R8(kRax, kRax);
                        } else if (from->bits == 16) {
                            assembler_.MovzxR64R16(kRax, kRax);
                        } else if (from->bits == 32) {
                            assembler_.MovR32R32(kRax, kRax);
                        }
                        if (IsI128(to)) {
                            assembler_.XorR32R32(kRdx, kRdx);
                            StoreSlotI128(inst.result, kRax, kRdx);
                        } else {
                            StoreSlotGpr(inst.result, to, kRax);
                        }
                        break;
                    case CastOp::Sext:
                        LoadScalarGpr(inst.a, from, kRax);
                        if (from->bits == 1) {
                            assembler_.AndR64Imm32(kRax, 1);
                            assembler_.NegR64(kRax);
                        } else if (from->bits == 8) {
                            assembler_.MovsxR64R8(kRax, kRax);
                        } else if (from->bits == 16) {
                            assembler_.MovsxR64R16(kRax, kRax);
                        } else if (from->bits == 32) {
                            assembler_.MovsxR64R32(kRax, kRax);
                        }
                        if (IsI128(to)) {
                            assembler_.MovR64R64(kRdx, kRax);
                            assembler_.ShiftImm8(8, 7 /* SAR */, kRdx, 63);
                            StoreSlotI128(inst.result, kRax, kRdx);
                        } else {
                            StoreSlotGpr(inst.result, to, kRax);
                        }
                        break;
                    case CastOp::Trunc:
                        if (IsI128(from)) {
                            LoadI128(inst.a, kRax, kRdx);
                        } else {
                            LoadScalarGpr(inst.a, from, kRax);
                        }
                        if (to->bits == 1) {
                            assembler_.AndR64Imm32(kRax, 1);
                        }
                        StoreSlotGpr(inst.result, to, kRax);
                        break;
                    case CastOp::PtrToInt:
                    case CastOp::PtrToAddr:
                    case CastOp::IntToPtr:
                        LoadScalarGpr(inst.a, from, kRax);
                        StoreSlotGpr(inst.result, to, kRax);
                        break;
                    case CastOp::Bitcast: {
                        const uint64_t sz_from = environment_.types.alloc_size(from);
                        const uint64_t sz_to = environment_.types.alloc_size(to);
                        if (sz_from != sz_to) {
                            Unsupported("bitcast size mismatch");
                        }
                        StoreValToMem(inst.a, from, kRbp, -function_.vals[inst.result].rbp_off);
                        break;
                    }
                    case CastOp::FPExt:
                        LoadFpXmm(inst.a, false, kXmm0, kRax);
                        assembler_.Cvtss2sd(kXmm0, kXmm0);
                        StoreSlotFp(inst.result, true, kXmm0);
                        break;
                    case CastOp::FPTrunc:
                        LoadFpXmm(inst.a, true, kXmm0, kRax);
                        assembler_.Cvtsd2ss(kXmm0, kXmm0);
                        StoreSlotFp(inst.result, false, kXmm0);
                        break;
                    case CastOp::SIToFP: {
                        const bool is_f64 = to->kind == IrTypeNode::Double;
                        if (IsI128(from)) {
                            const char* rt_sym = is_f64 ? "__floattidf" : "__floattisf";
                            if (environment_.is_windows) {
                                LoadI128(inst.a, kRax, kRdx);
                                assembler_.StoreMem(8, kRbp, -i128_tmp_a_, kRax);
                                assembler_.StoreMem(8, kRbp, -i128_tmp_a_ + 8, kRdx);
                                assembler_.LeaMem(kRcx, kRbp, -i128_tmp_a_);
                                assembler_.CallSym(rt_sym);
                            } else {
                                LoadI128(inst.a, kRdi, kRsi);
                                assembler_.CallSym(rt_sym);
                            }
                            StoreSlotFp(inst.result, is_f64, kXmm0);
                            break;
                        }
                        LoadScalarGpr(inst.a, from, kRax);
                        if (from->bits == 1) {
                            assembler_.AndR64Imm32(kRax, 1);
                            assembler_.NegR64(kRax);
                        } else if (from->bits == 8) {
                            assembler_.MovsxR64R8(kRax, kRax);
                        } else if (from->bits == 16) {
                            assembler_.MovsxR64R16(kRax, kRax);
                        } else if (from->bits == 32) {
                            assembler_.MovsxR64R32(kRax, kRax);
                        }
                        assembler_.CvtSi2fp(is_f64, true, kXmm0, kRax);
                        StoreSlotFp(inst.result, is_f64, kXmm0);
                        break;
                    }
                    case CastOp::UIToFP: {
                        const bool is_f64 = to->kind == IrTypeNode::Double;
                        if (IsI128(from)) {
                            const char* rt_sym = is_f64 ? "__floatuntidf" : "__floatuntisf";
                            if (environment_.is_windows) {
                                LoadI128(inst.a, kRax, kRdx);
                                assembler_.StoreMem(8, kRbp, -i128_tmp_a_, kRax);
                                assembler_.StoreMem(8, kRbp, -i128_tmp_a_ + 8, kRdx);
                                assembler_.LeaMem(kRcx, kRbp, -i128_tmp_a_);
                                assembler_.CallSym(rt_sym);
                            } else {
                                LoadI128(inst.a, kRdi, kRsi);
                                assembler_.CallSym(rt_sym);
                            }
                            StoreSlotFp(inst.result, is_f64, kXmm0);
                            break;
                        }
                        LoadScalarGpr(inst.a, from, kRax);
                        if (from->bits < 64) {
                            if (from->bits == 1) {
                                assembler_.AndR64Imm32(kRax, 1);
                            } else if (from->bits == 8) {
                                assembler_.MovzxR64R8(kRax, kRax);
                            } else if (from->bits == 16) {
                                assembler_.MovzxR64R16(kRax, kRax);
                            } else if (from->bits == 32) {
                                assembler_.MovR32R32(kRax, kRax);
                            }
                            assembler_.CvtSi2fp(is_f64, true, kXmm0, kRax);
                        } else {
                            const uint32_t big = assembler_.NewLabel(), done = assembler_.NewLabel();
                            assembler_.TestRr(8, kRax, kRax);
                            assembler_.Jcc(kCcS, big);
                            assembler_.CvtSi2fp(is_f64, true, kXmm0, kRax);
                            assembler_.Jmp(done);
                            assembler_.Bind(big);
                            // (x >> 1) | (x & 1), convert, double
                            assembler_.MovR64R64(kRcx, kRax);
                            assembler_.ShiftImm8(8, 5 /* SHR */, kRax, 1);
                            assembler_.AndR64Imm32(kRcx, 1);
                            assembler_.OrRr(8, kRax, kRcx);
                            assembler_.CvtSi2fp(is_f64, true, kXmm0, kRax);
                            assembler_.FpBinop(is_f64, 0x58U /* ADD */, kXmm0, kXmm0);
                            assembler_.Bind(done);
                        }
                        StoreSlotFp(inst.result, is_f64, kXmm0);
                        break;
                    }
                    case CastOp::FPToSI: {
                        const bool is_f64 = from->kind == IrTypeNode::Double;
                        LoadFpXmm(inst.a, is_f64, kXmm0, kRax);
                        if (IsI128(to)) {
                            const char* rt_sym = is_f64 ? "__fixdfti" : "__fixsfti";
                            assembler_.CallSym(rt_sym);
                            if (environment_.is_windows) {
                                assembler_.MovGprXmm(true, kRax, kXmm0);
                                assembler_.Pshufd(kXmm0, kXmm0, 0xEEU);
                                assembler_.MovGprXmm(true, kRdx, kXmm0);
                            }
                            StoreSlotI128(inst.result, kRax, kRdx);
                            break;
                        }
                        assembler_.CvttFp2si(is_f64, true, kRax, kXmm0);
                        StoreSlotGpr(inst.result, to, kRax);
                        break;
                    }
                    case CastOp::FPToUI: {
                        const bool is_f64 = from->kind == IrTypeNode::Double;
                        LoadFpXmm(inst.a, is_f64, kXmm0, kRax);
                        if (IsI128(to)) {
                            const char* rt_sym = is_f64 ? "__fixunsdfti" : "__fixunssfti";
                            assembler_.CallSym(rt_sym);
                            if (environment_.is_windows) {
                                assembler_.MovGprXmm(true, kRax, kXmm0);
                                assembler_.Pshufd(kXmm0, kXmm0, 0xEEU);
                                assembler_.MovGprXmm(true, kRdx, kXmm0);
                            }
                            StoreSlotI128(inst.result, kRax, kRdx);
                            break;
                        }
                        if (to->bits < 64) {
                            assembler_.CvttFp2si(is_f64, true, kRax, kXmm0);
                        } else {
                            // Compare against 2^63: 0x43E0000000000000 (f64) or 0x5F000000 (f32)
                            assembler_.MovImm64(kRcx, is_f64 ? 0x43E0000000000000ULL : 0x5F000000ULL);
                            assembler_.MovXmmGpr(is_f64, kXmm1, kRcx);
                            const uint32_t big = assembler_.NewLabel(), done = assembler_.NewLabel();
                            assembler_.Ucomi(is_f64, kXmm0, kXmm1);
                            assembler_.Jcc(kCcAe, big);
                            assembler_.CvttFp2si(is_f64, true, kRax, kXmm0);
                            assembler_.Jmp(done);
                            assembler_.Bind(big);
                            assembler_.FpBinop(is_f64, 0x5CU /* SUB */, kXmm0, kXmm1);
                            assembler_.CvttFp2si(is_f64, true, kRax, kXmm0);
                            assembler_.MovImm64(kRcx, 0x8000000000000000ULL);
                            assembler_.XorRr(8, kRax, kRcx);
                            assembler_.Bind(done);
                        }
                        StoreSlotGpr(inst.result, to, kRax);
                        break;
                    }
                    }
}

}  // namespace crux::x64
