#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <utility>
#include <vector>

#include "backend/x64/Abi.hpp"
#include "backend/x64/Function.hpp"
#include "backend/x64/FunctionEncoder.hpp"
#include "backend/x64/FunctionIr.hpp"
#include "backend/x64/Registers.hpp"
#include "backend/x64/ValueTypes.hpp"
#include "ir/Builder.hpp"

namespace Agni::x64 {

using Lowering::AtomicRmw;
using Lowering::IrType;
using Lowering::IrTypeNode;
using Lowering::Ref;

void FunctionEncoder::EmitAtomicRmw(const FastInst& inst) {
  const unsigned b = ValBytes(inst.type);
  const auto rmw = static_cast<AtomicRmw>(inst.op);
  LoadScalarGpr(inst.a, environment_.types.ptr(), kR9);
  LoadScalarGpr(inst.b, inst.type, kRcx);
  if (rmw == AtomicRmw::Xchg) {
    assembler_.XchgMemR(b, kR9, 0, kRcx);
    StoreSlotGpr(inst.result, inst.type, kRcx);
  } else if (rmw == AtomicRmw::Add) {
    assembler_.LockXaddMemR(b, kR9, 0, kRcx);
    StoreSlotGpr(inst.result, inst.type, kRcx);
  } else if (rmw == AtomicRmw::Sub) {
    assembler_.NegR(b, kRcx);
    assembler_.LockXaddMemR(b, kR9, 0, kRcx);
    StoreSlotGpr(inst.result, inst.type, kRcx);
  } else {
    // CAS retry loop: RAX = old, RDX = desired, RCX = rhs, R9 = ptr
    assembler_.LoadMem(b, kRax, kR9, 0);
    const uint32_t retry = assembler_.NewLabel();
    assembler_.Bind(retry);
    assembler_.MovR64R64(kRdx, kRax);
    switch (rmw) {
      case AtomicRmw::And:
        assembler_.AndRr(b, kRdx, kRcx);
        break;
      case AtomicRmw::Or:
        assembler_.OrRr(b, kRdx, kRcx);
        break;
      case AtomicRmw::Xor:
        assembler_.XorRr(b, kRdx, kRcx);
        break;
      case AtomicRmw::Nand:
        assembler_.AndRr(b, kRdx, kRcx);
        assembler_.NotR(b, kRdx);
        break;
      case AtomicRmw::Min: {
        const uint32_t keep = assembler_.NewLabel();
        assembler_.CmpRr(b, kRcx, kRdx);
        assembler_.Jcc(kCcGe, keep);
        assembler_.MovR64R64(kRdx, kRcx);
        assembler_.Bind(keep);
        break;
      }
      case AtomicRmw::Max: {
        const uint32_t keep = assembler_.NewLabel();
        assembler_.CmpRr(b, kRcx, kRdx);
        assembler_.Jcc(kCcLe, keep);
        assembler_.MovR64R64(kRdx, kRcx);
        assembler_.Bind(keep);
        break;
      }
      case AtomicRmw::UMin: {
        const uint32_t keep = assembler_.NewLabel();
        assembler_.CmpRr(b, kRcx, kRdx);
        assembler_.Jcc(kCcAe, keep);
        assembler_.MovR64R64(kRdx, kRcx);
        assembler_.Bind(keep);
        break;
      }
      case AtomicRmw::UMax: {
        const uint32_t keep = assembler_.NewLabel();
        assembler_.CmpRr(b, kRcx, kRdx);
        assembler_.Jcc(kCcBe, keep);
        assembler_.MovR64R64(kRdx, kRcx);
        assembler_.Bind(keep);
        break;
      }
      default:
        FailUnsupported("unsupported atomic_rmw op");
        return;
    }
    assembler_.LockCmpxchgMemR(b, kR9, 0, kRdx);
    assembler_.Jcc(kCcNe, retry);
    StoreSlotGpr(inst.result, inst.type, kRax);
  }
}

void FunctionEncoder::EmitGep(const FastInst& inst) {
  LoadScalarGpr(inst.a, environment_.types.ptr(), kRax);
  IrType cur_ty = inst.type2;
  for (size_t i = 0; i < inst.gep_indices.size(); ++i) {
    const IrType idx_ty = inst.gep_indices[i].first;
    const Ref idx_ref = inst.gep_indices[i].second;
    uint64_t stride = 0;
    if (i == 0) {
      stride = environment_.types.alloc_size(cur_ty);
    } else if (cur_ty->kind == IrTypeNode::Array) {
      cur_ty = cur_ty->element;
      stride = environment_.types.alloc_size(cur_ty);
    } else if (cur_ty->kind == IrTypeNode::Struct) {
      const auto& fv = function_.vals[DecodeIdx(idx_ref)];
      const auto fi = static_cast<size_t>(fv.imm);
      const auto foff = PhysicalFieldOffset(environment_.types, cur_ty, fi);
      if (!foff) {
        FailUnsupported(foff.error());
        return;
      }
      if (*foff != 0) {
        if (*foff > static_cast<uint64_t>(std::numeric_limits<int32_t>::max())) {
          FailUnsupported("struct field offset exceeds int32");
          return;
        }
        assembler_.AddR64Imm32(kRax, static_cast<int32_t>(*foff));
      }
      cur_ty = (*environment_.types.fields(cur_ty))[fi];
      continue;
    }
    if (stride == 0) {
      continue;
    }
    if (IsFnRef(idx_ref) && function_.vals[DecodeIdx(idx_ref)].is_const_int) {
      const auto& fv = function_.vals[DecodeIdx(idx_ref)];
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
        FailUnsupported("unsupported GEP index width");
        return;
      }
      const int64_t byte_off =
          static_cast<int64_t>(static_cast<uint64_t>(ci) * stride);
      if (byte_off != 0) {
        if (byte_off >= std::numeric_limits<int32_t>::min() &&
            byte_off <= std::numeric_limits<int32_t>::max()) {
          assembler_.AddR64Imm32(kRax, static_cast<int32_t>(byte_off));
        } else {
          assembler_.MovImm64(kRcx, static_cast<uint64_t>(byte_off));
          assembler_.AddRr(8, kRax, kRcx);
        }
      }
    } else {
      LoadScalarGpr(idx_ref, idx_ty, kRcx);
      if (idx_ty->bits == 32) {
        assembler_.MovsxR64R32(kRcx, kRcx);
      } else if (idx_ty->bits == 16) {
        assembler_.MovsxR64R16(kRcx, kRcx);
      } else if (idx_ty->bits == 8) {
        assembler_.MovsxR64R8(kRcx, kRcx);
      } else if (idx_ty->bits == 1) {
        assembler_.AndR64Imm32(kRcx, 1);
        assembler_.NegR64(kRcx);
      } else if (idx_ty->bits != 64) {
        FailUnsupported("unsupported GEP index width");
        return;
      }
      if (stride != 1) {
        assembler_.MovImm64(kRdx, stride);
        assembler_.ImulRr(8, kRcx, kRdx);
      }
      assembler_.AddRr(8, kRax, kRcx);
    }
  }
  StoreSlotGpr(inst.result, environment_.types.ptr(), kRax);
}

}  // namespace Agni::x64
