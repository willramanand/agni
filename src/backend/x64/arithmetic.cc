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

using lowering::BinOp;
using lowering::IrTypeNode;

void FunctionEncoder::EmitBinary(const FastInst& inst) {
                    const auto bop = static_cast<BinOp>(inst.op);
                    if (IsFpType(inst.type)) {
                        const bool is_f64 = inst.type->kind == IrTypeNode::Double;
                        LoadFpXmm(inst.a, is_f64, kXmm0, kRax);
                        LoadFpXmm(inst.b, is_f64, kXmm1, kRax);
                        uint8_t fp_op = 0x58U;
                        if (bop == BinOp::FSub) {
                            fp_op = 0x5CU;
                        } else if (bop == BinOp::FMul) {
                            fp_op = 0x59U;
                        } else if (bop == BinOp::FDiv) {
                            fp_op = 0x5EU;
                        }
                        assembler_.FpBinop(is_f64, fp_op, kXmm0, kXmm1);
                        StoreSlotFp(inst.result, is_f64, kXmm0);
                        return;
                    }
                    if (IsI128(inst.type)) {
                        if (bop == BinOp::SDiv || bop == BinOp::ExactSDiv || bop == BinOp::UDiv ||
                            bop == BinOp::SRem || bop == BinOp::URem) {
                            const char* rt_sym = (bop == BinOp::UDiv)   ? "__udivti3"
                                                 : (bop == BinOp::URem) ? "__umodti3"
                                                 : (bop == BinOp::SRem) ? "__modti3"
                                                                        : "__divti3";
                            if (environment_.is_windows) {
                                // Win64 clang_rt.builtins ABI: (&a in RCX, &b in RDX) -> XMM0!
                                LoadI128(inst.a, kRax, kRdx);
                                assembler_.StoreMem(8, kRbp, -i128_tmp_a_, kRax);
                                assembler_.StoreMem(8, kRbp, -i128_tmp_a_ + 8, kRdx);
                                LoadI128(inst.b, kRax, kRdx);
                                assembler_.StoreMem(8, kRbp, -i128_tmp_b_, kRax);
                                assembler_.StoreMem(8, kRbp, -i128_tmp_b_ + 8, kRdx);
                                assembler_.LeaMem(kRcx, kRbp, -i128_tmp_a_);
                                assembler_.LeaMem(kRdx, kRbp, -i128_tmp_b_);
                                assembler_.CallSym(rt_sym);
                                assembler_.MovGprXmm(true, kRax, kXmm0);
                                assembler_.Pshufd(kXmm0, kXmm0, 0xEEU);
                                assembler_.MovGprXmm(true, kRdx, kXmm0);
                                StoreSlotI128(inst.result, kRax, kRdx);
                            } else {
                                // Linux SysV ABI: (RDI:RSI, RDX:RCX) -> RAX:RDX
                                LoadI128(inst.a, kRdi, kRsi);
                                LoadI128(inst.b, kRdx, kRcx);
                                assembler_.CallSym(rt_sym);
                                StoreSlotI128(inst.result, kRax, kRdx);
                            }
                            return;
                        }
                        if (bop == BinOp::Mul) {
                            LoadI128(inst.a, kRax, kR8);
                            LoadI128(inst.b, kRcx, kR9);
                            assembler_.ImulRr(8, kR8, kRcx); // a_hi * b_lo
                            assembler_.ImulRr(8, kR9, kRax); // b_hi * a_lo
                            assembler_.AddRr(8, kR8, kR9);
                            assembler_.MulR(8, kRcx); // a_lo * b_lo -> RDX:RAX
                            assembler_.AddRr(8, kRdx, kR8);
                            StoreSlotI128(inst.result, kRax, kRdx);
                            return;
                        }
                        LoadI128(inst.a, kRax, kRdx);
                        LoadI128(inst.b, kRcx, kR8);
                        switch (bop) {
                        case BinOp::Add:
                            assembler_.AddRr(8, kRax, kRcx);
                            assembler_.AdcR64R64(kRdx, kR8);
                            break;
                        case BinOp::Sub:
                            assembler_.SubRr(8, kRax, kRcx);
                            assembler_.SbbR64R64(kRdx, kR8);
                            break;
                        case BinOp::And:
                            assembler_.AndRr(8, kRax, kRcx);
                            assembler_.AndRr(8, kRdx, kR8);
                            break;
                        case BinOp::Or:
                            assembler_.OrRr(8, kRax, kRcx);
                            assembler_.OrRr(8, kRdx, kR8);
                            break;
                        case BinOp::Xor:
                            assembler_.XorRr(8, kRax, kRcx);
                            assembler_.XorRr(8, kRdx, kR8);
                            break;
                        case BinOp::Shl: {
                            const uint32_t ge64 = assembler_.NewLabel(), done = assembler_.NewLabel();
                            assembler_.TestR8Imm8(kRcx, 64);
                            assembler_.Jcc(kCcNe, ge64);
                            assembler_.ShldR64R64Cl(kRdx, kRax);
                            assembler_.ShiftCl(8, 4 /* SHL */, kRax);
                            assembler_.Jmp(done);
                            assembler_.Bind(ge64);
                            assembler_.MovR64R64(kRdx, kRax);
                            assembler_.ShiftCl(8, 4 /* SHL */, kRdx);
                            assembler_.XorR32R32(kRax, kRax);
                            assembler_.Bind(done);
                            break;
                        }
                        case BinOp::LShr: {
                            const uint32_t ge64 = assembler_.NewLabel(), done = assembler_.NewLabel();
                            assembler_.TestR8Imm8(kRcx, 64);
                            assembler_.Jcc(kCcNe, ge64);
                            assembler_.ShrdR64R64Cl(kRax, kRdx);
                            assembler_.ShiftCl(8, 5 /* SHR */, kRdx);
                            assembler_.Jmp(done);
                            assembler_.Bind(ge64);
                            assembler_.MovR64R64(kRax, kRdx);
                            assembler_.ShiftCl(8, 5 /* SHR */, kRax);
                            assembler_.XorR32R32(kRdx, kRdx);
                            assembler_.Bind(done);
                            break;
                        }
                        case BinOp::AShr: {
                            const uint32_t ge64 = assembler_.NewLabel(), done = assembler_.NewLabel();
                            assembler_.TestR8Imm8(kRcx, 64);
                            assembler_.Jcc(kCcNe, ge64);
                            assembler_.ShrdR64R64Cl(kRax, kRdx);
                            assembler_.ShiftCl(8, 7 /* SAR */, kRdx);
                            assembler_.Jmp(done);
                            assembler_.Bind(ge64);
                            assembler_.MovR64R64(kRax, kRdx);
                            assembler_.ShiftCl(8, 7 /* SAR */, kRax);
                            assembler_.ShiftImm8(8, 7 /* SAR */, kRdx, 63);
                            assembler_.Bind(done);
                            break;
                        }
                        default:
                            Unsupported("unsupported i128 binary op");
                        }
                        StoreSlotI128(inst.result, kRax, kRdx);
                        return;
                    }
                    const unsigned b = ValBytes(inst.type);
                    LoadScalarGpr(inst.a, inst.type, kRax);
                    LoadScalarGpr(inst.b, inst.type, kRcx);
                    switch (bop) {
                    case BinOp::Add:
                        assembler_.AddRr(b, kRax, kRcx);
                        break;
                    case BinOp::Sub:
                        assembler_.SubRr(b, kRax, kRcx);
                        break;
                    case BinOp::Mul:
                        assembler_.ImulRr(b, kRax, kRcx);
                        break;
                    case BinOp::SDiv:
                    case BinOp::ExactSDiv:
                        assembler_.Divmod(b, true, false, kRcx);
                        break;
                    case BinOp::UDiv:
                        assembler_.Divmod(b, false, false, kRcx);
                        break;
                    case BinOp::SRem:
                        assembler_.Divmod(b, true, true, kRcx);
                        break;
                    case BinOp::URem:
                        assembler_.Divmod(b, false, true, kRcx);
                        break;
                    case BinOp::Shl:
                        assembler_.ShiftCl(b, 4, kRax);
                        break;
                    case BinOp::LShr:
                        assembler_.ShiftCl(b, 5, kRax);
                        break;
                    case BinOp::AShr:
                        assembler_.ShiftCl(b, 7, kRax);
                        break;
                    case BinOp::And:
                        assembler_.AndRr(b, kRax, kRcx);
                        break;
                    case BinOp::Or:
                        assembler_.OrRr(b, kRax, kRcx);
                        break;
                    case BinOp::Xor:
                        assembler_.XorRr(b, kRax, kRcx);
                        break;
                    default:
                        Unsupported("unsupported binary op");
                    }
                    if (inst.type->kind == IrTypeNode::Int && inst.type->bits == 1) {
                        assembler_.AndR64Imm32(kRax, 1);
                    }
                    StoreSlotGpr(inst.result, inst.type, kRax);
}

}  // namespace crux::x64
