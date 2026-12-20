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

using lowering::FPred;
using lowering::IrTypeNode;
using lowering::Pred;

void FunctionEncoder::EmitICmp(const FastInst& inst) {
                    const auto pred = static_cast<Pred>(inst.op);
                    if (IsI128(inst.type)) {
                        LoadI128(inst.a, kRax, kRdx);
                        LoadI128(inst.b, kRcx, kR8);
                        if (pred == Pred::Eq || pred == Pred::Ne) {
                            assembler_.XorRr(8, kRax, kRcx);
                            assembler_.XorRr(8, kRdx, kR8);
                            assembler_.OrRr(8, kRax, kRdx);
                            assembler_.Setcc(pred == Pred::Eq ? kCcE : kCcNe, kRax);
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
                            const uint32_t hi_eq = assembler_.NewLabel(), done = assembler_.NewLabel();
                            assembler_.CmpRr(8, kRdx, kR8);
                            assembler_.Jcc(kCcE, hi_eq);
                            assembler_.Setcc(hi_cc, kRax);
                            assembler_.Jmp(done);
                            assembler_.Bind(hi_eq);
                            assembler_.CmpRr(8, kRax, kRcx);
                            assembler_.Setcc(lo_cc, kRax);
                            assembler_.Bind(done);
                        }
                        StoreSlotGpr(inst.result, environment_.types.i1(), kRax);
                        return;
                    }
                    const unsigned b = ValBytes(inst.type);
                    LoadScalarGpr(inst.a, inst.type, kRax);
                    LoadScalarGpr(inst.b, inst.type, kRcx);
                    if (inst.type->kind == IrTypeNode::Int && inst.type->bits == 1) {
                        assembler_.AndR64Imm32(kRax, 1);
                        assembler_.AndR64Imm32(kRcx, 1);
                        if (pred == Pred::Slt || pred == Pred::Sle || pred == Pred::Sgt ||
                            pred == Pred::Sge) {
                            assembler_.NegR64(kRax);
                            assembler_.NegR64(kRcx);
                        }
                    }
                    assembler_.CmpRr(b, kRax, kRcx);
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
                    assembler_.Setcc(cc, kRax);
                    StoreSlotGpr(inst.result, environment_.types.i1(), kRax);
}

void FunctionEncoder::EmitFCmp(const FastInst& inst) {
                    const bool is_f64 = inst.type->kind == IrTypeNode::Double;
                    LoadFpXmm(inst.a, is_f64, kXmm0, kRax);
                    LoadFpXmm(inst.b, is_f64, kXmm1, kRax);
                    switch (static_cast<FPred>(inst.op)) {
                    case FPred::Oeq:
                        assembler_.Ucomi(is_f64, kXmm0, kXmm1);
                        assembler_.Setcc(kCcNp, kRax);
                        assembler_.Setcc(kCcE, kRcx);
                        assembler_.AndRr(1, kRax, kRcx);
                        break;
                    case FPred::Une:
                        assembler_.Ucomi(is_f64, kXmm0, kXmm1);
                        assembler_.Setcc(kCcP, kRax);
                        assembler_.Setcc(kCcNe, kRcx);
                        assembler_.OrRr(1, kRax, kRcx);
                        break;
                    case FPred::Ogt:
                        assembler_.Ucomi(is_f64, kXmm0, kXmm1);
                        assembler_.Setcc(kCcA, kRax);
                        break;
                    case FPred::Oge:
                        assembler_.Ucomi(is_f64, kXmm0, kXmm1);
                        assembler_.Setcc(kCcAe, kRax);
                        break;
                    case FPred::Olt:
                        assembler_.Ucomi(is_f64, kXmm1, kXmm0);
                        assembler_.Setcc(kCcA, kRax);
                        break;
                    case FPred::Ole:
                        assembler_.Ucomi(is_f64, kXmm1, kXmm0);
                        assembler_.Setcc(kCcAe, kRax);
                        break;
                    case FPred::Uno:
                        assembler_.Ucomi(is_f64, kXmm0, kXmm1);
                        assembler_.Setcc(kCcP, kRax);
                        break;
                    }
                    StoreSlotGpr(inst.result, environment_.types.i1(), kRax);
}

}  // namespace crux::x64
