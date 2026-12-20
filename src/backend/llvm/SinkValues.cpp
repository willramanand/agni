#include <llvm-c/Core.h>
#include <llvm-c/Types.h>

#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "backend/llvm/LlvmSink.hpp"
#include "backend/llvm/SinkSupport.hpp"
#include "ir/Builder.hpp"

namespace Agni {

using Lowering::IrType;
using Lowering::Ref;

namespace {
LLVMIntPredicate Predicate(Lowering::Pred pred) {
  switch (pred) {
    case Lowering::Pred::Eq:
      return LLVMIntEQ;
    case Lowering::Pred::Ne:
      return LLVMIntNE;
    case Lowering::Pred::Slt:
      return LLVMIntSLT;
    case Lowering::Pred::Sle:
      return LLVMIntSLE;
    case Lowering::Pred::Sgt:
      return LLVMIntSGT;
    case Lowering::Pred::Sge:
      return LLVMIntSGE;
    case Lowering::Pred::Ult:
      return LLVMIntULT;
    case Lowering::Pred::Ule:
      return LLVMIntULE;
    case Lowering::Pred::Ugt:
      return LLVMIntUGT;
    case Lowering::Pred::Uge:
      return LLVMIntUGE;
  }
  llvm_internal::SinkError("unknown icmp predicate");
}
LLVMRealPredicate Predicate(Lowering::FPred pred) {
  switch (pred) {
    case Lowering::FPred::Oeq:
      return LLVMRealOEQ;
    case Lowering::FPred::Une:
      return LLVMRealUNE;
    case Lowering::FPred::Olt:
      return LLVMRealOLT;
    case Lowering::FPred::Ole:
      return LLVMRealOLE;
    case Lowering::FPred::Ogt:
      return LLVMRealOGT;
    case Lowering::FPred::Oge:
      return LLVMRealOGE;
    case Lowering::FPred::Uno:
      return LLVMRealUNO;
  }
  llvm_internal::SinkError("unknown fcmp predicate");
}
LLVMOpcode Opcode(Lowering::BinOp op) {
  switch (op) {
    case Lowering::BinOp::Add:
      return LLVMAdd;
    case Lowering::BinOp::Sub:
      return LLVMSub;
    case Lowering::BinOp::Mul:
      return LLVMMul;
    case Lowering::BinOp::SDiv:
      return LLVMSDiv;
    case Lowering::BinOp::UDiv:
      return LLVMUDiv;
    case Lowering::BinOp::SRem:
      return LLVMSRem;
    case Lowering::BinOp::URem:
      return LLVMURem;
    case Lowering::BinOp::Shl:
      return LLVMShl;
    case Lowering::BinOp::AShr:
      return LLVMAShr;
    case Lowering::BinOp::LShr:
      return LLVMLShr;
    case Lowering::BinOp::And:
      return LLVMAnd;
    case Lowering::BinOp::Or:
      return LLVMOr;
    case Lowering::BinOp::Xor:
      return LLVMXor;
    case Lowering::BinOp::FAdd:
      return LLVMFAdd;
    case Lowering::BinOp::FSub:
      return LLVMFSub;
    case Lowering::BinOp::FMul:
      return LLVMFMul;
    case Lowering::BinOp::FDiv:
      return LLVMFDiv;
    case Lowering::BinOp::ExactSDiv:
      return LLVMSDiv;
  }
  llvm_internal::SinkError("unknown binary operator");
}
LLVMOpcode Opcode(Lowering::CastOp op) {
  switch (op) {
    case Lowering::CastOp::Sext:
      return LLVMSExt;
    case Lowering::CastOp::Zext:
      return LLVMZExt;
    case Lowering::CastOp::Trunc:
      return LLVMTrunc;
    case Lowering::CastOp::SIToFP:
      return LLVMSIToFP;
    case Lowering::CastOp::UIToFP:
      return LLVMUIToFP;
    case Lowering::CastOp::FPToSI:
      return LLVMFPToSI;
    case Lowering::CastOp::FPToUI:
      return LLVMFPToUI;
    case Lowering::CastOp::FPTrunc:
      return LLVMFPTrunc;
    case Lowering::CastOp::FPExt:
      return LLVMFPExt;
    case Lowering::CastOp::PtrToInt:
      return LLVMPtrToInt;
    case Lowering::CastOp::PtrToAddr:
      return LLVMPtrToAddr;
    case Lowering::CastOp::IntToPtr:
      return LLVMIntToPtr;
    case Lowering::CastOp::Bitcast:
      return LLVMBitCast;
  }
  llvm_internal::SinkError("unknown cast");
}
}  // namespace
Ref LlvmSink::gep(IrType source, Ref base,
                  const std::vector<std::pair<IrType, Ref>>& indices,
                  bool inbounds) {
  LLVMValueRef small_ops[8];
  std::vector<LLVMValueRef> heap_ops;
  LLVMValueRef* op_data = small_ops;
  if (indices.size() > std::size(small_ops)) {
    heap_ops.resize(indices.size());
    op_data = heap_ops.data();
  }
  bool constant_indices = true;
  for (size_t i = 0; i < indices.size(); ++i) {
    const auto* rec = static_cast<const Record*>(indices[i].second.p);
    op_data[i] = rec->value;
    constant_indices = constant_indices && rec->integer;
  }
  auto* built =
      inbounds
          ? api_.LLVMBuildInBoundsGEP2(
                resources_.builder, LlvmType(source), ValueOf(base), op_data,
                static_cast<unsigned>(indices.size()), TemporaryName())
          : api_.LLVMBuildGEP2(
                resources_.builder, LlvmType(source), ValueOf(base), op_data,
                static_cast<unsigned>(indices.size()), TemporaryName());
  // TextSink's rule (a global or null base, or such a GEP; integer() indices),
  // decided on what each operand was made as: the IRBuilder also folds a GEP on
  // a constant TextSink prints as
  // `%vN` (an extract of a constant aggregate), which stays a counted
  // instruction there.
  const auto* from = static_cast<const Record*>(base.p);
  const bool constant_base = from->folded_gep || from->address;
  auto made = MakeRef(built);
  records_.back().folded_gep = constant_base && constant_indices;
  return made;
}
bool LlvmSink::folded(Ref folded_value) const {
  if (!folded_value) {
    llvm_internal::SinkError("use of a null IR value");
  }
  return static_cast<const Record*>(folded_value.p)->folded_gep;
}
Ref LlvmSink::icmp(Lowering::Pred pred, IrType, Ref a, Ref b) {
  return MakeRef(api_.LLVMBuildICmp(resources_.builder, Predicate(pred),
                                    ValueOf(a), ValueOf(b), TemporaryName()));
}
Ref LlvmSink::fcmp(Lowering::FPred pred, IrType, Ref a, Ref b) {
  return MakeRef(api_.LLVMBuildFCmp(resources_.builder, Predicate(pred),
                                    ValueOf(a), ValueOf(b), TemporaryName()));
}
Ref LlvmSink::select(IrType, Ref condition, Ref a, Ref b) {
  return MakeRef(api_.LLVMBuildSelect(resources_.builder, ValueOf(condition),
                                      ValueOf(a), ValueOf(b), TemporaryName()));
}
Ref LlvmSink::binary(Lowering::BinOp op, IrType, Ref a, Ref b) {
  if (op == Lowering::BinOp::ExactSDiv) {
    return MakeRef(api_.LLVMBuildExactSDiv(resources_.builder, ValueOf(a),
                                           ValueOf(b), TemporaryName()));
  }
  return MakeRef(api_.LLVMBuildBinOp(resources_.builder, Opcode(op), ValueOf(a),
                                     ValueOf(b), TemporaryName()));
}
Ref LlvmSink::fneg(IrType, Ref a) {
  return MakeRef(
      api_.LLVMBuildFNeg(resources_.builder, ValueOf(a), TemporaryName()));
}
Ref LlvmSink::cast(Lowering::CastOp op, IrType, Ref operand, IrType to) {
  return MakeRef(api_.LLVMBuildCast(resources_.builder, Opcode(op),
                                    ValueOf(operand), LlvmType(to),
                                    TemporaryName()));
}
Ref LlvmSink::extract(IrType, Ref aggregate, size_t index) {
  return MakeRef(api_.LLVMBuildExtractValue(
      resources_.builder, ValueOf(aggregate), static_cast<unsigned>(index),
      TemporaryName()));
}
Ref LlvmSink::insert(IrType, Ref aggregate, IrType, Ref element, size_t index) {
  return MakeRef(api_.LLVMBuildInsertValue(
      resources_.builder, ValueOf(aggregate), ValueOf(element),
      static_cast<unsigned>(index), TemporaryName()));
}
Ref LlvmSink::extract_element(IrType, Ref vector, Ref index) {
  return MakeRef(api_.LLVMBuildExtractElement(
      resources_.builder, ValueOf(vector), ValueOf(index), TemporaryName()));
}
Ref LlvmSink::insert_element(IrType, Ref vector, Ref element, Ref index) {
  return MakeRef(api_.LLVMBuildInsertElement(resources_.builder,
                                             ValueOf(vector), ValueOf(element),
                                             ValueOf(index), TemporaryName()));
}
Ref LlvmSink::shuffle(IrType, Ref a, Ref b, IrType,
                      const std::vector<uint32_t>& mask) {
  auto* i32 = api_.LLVMInt32TypeInContext(context_);
  std::vector<LLVMValueRef> lanes;
  lanes.reserve(mask.size());
  for (const auto index : mask) {
    lanes.push_back(api_.LLVMConstInt(i32, index, 0));
  }
  auto* constant =
      api_.LLVMConstVector(lanes.data(), static_cast<unsigned>(lanes.size()));
  return MakeRef(api_.LLVMBuildShuffleVector(
      resources_.builder, ValueOf(a), ValueOf(b), constant, TemporaryName()));
}
Ref LlvmSink::phi(IrType ir,
                  const std::vector<std::pair<Ref, std::string>>& incoming) {
  auto* built =
      api_.LLVMBuildPhi(resources_.builder, LlvmType(ir), TemporaryName());
  std::vector<LLVMValueRef> values;
  std::vector<LLVMBasicBlockRef> blocks;
  values.reserve(incoming.size());
  blocks.reserve(incoming.size());
  for (const auto& [operand, from] : incoming) {
    values.push_back(ValueOf(operand));
    blocks.push_back(BlockFor(from));
  }
  api_.LLVMAddIncoming(built, values.data(), blocks.data(),
                       static_cast<unsigned>(values.size()));
  return MakeRef(built);
}

}  // namespace Agni
