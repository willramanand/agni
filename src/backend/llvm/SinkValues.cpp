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

namespace Agni
{

using Lowering::IrType;
using Lowering::Ref;

namespace
{
auto Predicate(Lowering::Pred pred) -> LLVMIntPredicate
{
    switch (pred)
    {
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
    LlvmInternal::SinkError("unknown icmp predicate");
}
auto Predicate(Lowering::FPred pred) -> LLVMRealPredicate
{
    switch (pred)
    {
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
    LlvmInternal::SinkError("unknown fcmp predicate");
}
auto Opcode(Lowering::BinOp op) -> LLVMOpcode
{
    switch (op)
    {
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
    LlvmInternal::SinkError("unknown binary operator");
}
auto Opcode(Lowering::CastOp op) -> LLVMOpcode
{
    switch (op)
    {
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
    LlvmInternal::SinkError("unknown cast");
}
} // namespace
auto LlvmSink::Gep(IrType source, Ref base, const std::vector<std::pair<IrType, Ref>>& indices, bool inbounds) -> Ref
{
    LLVMValueRef smallOps[8];
    std::vector<LLVMValueRef> heapOps;
    LLVMValueRef* opData = smallOps;
    if (indices.size() > std::size(smallOps))
    {
        heapOps.resize(indices.size());
        opData = heapOps.data();
    }
    bool constantIndices = true;
    for (size_t i = 0; i < indices.size(); ++i)
    {
        const auto* rec = static_cast<const Record*>(indices[i].second.m_P);
        opData[i] = rec->m_Value;
        constantIndices = constantIndices && rec->m_Integer;
    }
    auto* built = inbounds
                      ? m_Api.m_LlvmBuildInBoundsGeP2(m_Resources.m_Builder, LlvmType(source), ValueOf(base), opData,
                                                      static_cast<unsigned>(indices.size()), TemporaryName())
                      : m_Api.m_LlvmBuildGeP2(m_Resources.m_Builder, LlvmType(source), ValueOf(base), opData,
                                              static_cast<unsigned>(indices.size()), TemporaryName());
    // TextSink's rule (a global or null base, or such a GEP; integer() indices),
    // decided on what each operand was made as: the IRBuilder also folds a GEP on
    // a constant TextSink prints as
    // `%vN` (an extract of a constant aggregate), which stays a counted
    // instruction there.
    const auto* from = static_cast<const Record*>(base.m_P);
    const bool k_ConstantBase = from->m_FoldedGep || from->m_Address;
    auto made = MakeRef(built);
    m_Records.back().m_FoldedGep = k_ConstantBase && constantIndices;
    return made;
}
auto LlvmSink::Folded(Ref foldedValue) const -> bool
{
    if (!foldedValue)
    {
        LlvmInternal::SinkError("use of a null IR value");
    }
    return static_cast<const Record*>(foldedValue.m_P)->m_FoldedGep;
}
auto LlvmSink::Icmp(Lowering::Pred pred, IrType, Ref a, Ref b) -> Ref
{
    return MakeRef(
        m_Api.m_LlvmBuildICmp(m_Resources.m_Builder, Predicate(pred), ValueOf(a), ValueOf(b), TemporaryName()));
}
auto LlvmSink::Fcmp(Lowering::FPred pred, IrType, Ref a, Ref b) -> Ref
{
    return MakeRef(
        m_Api.m_LlvmBuildFCmp(m_Resources.m_Builder, Predicate(pred), ValueOf(a), ValueOf(b), TemporaryName()));
}
auto LlvmSink::Select(IrType, Ref condition, Ref a, Ref b) -> Ref
{
    return MakeRef(
        m_Api.m_LlvmBuildSelect(m_Resources.m_Builder, ValueOf(condition), ValueOf(a), ValueOf(b), TemporaryName()));
}
auto LlvmSink::Binary(Lowering::BinOp op, IrType, Ref a, Ref b) -> Ref
{
    if (op == Lowering::BinOp::ExactSDiv)
    {
        return MakeRef(m_Api.m_LlvmBuildExactSDiv(m_Resources.m_Builder, ValueOf(a), ValueOf(b), TemporaryName()));
    }
    return MakeRef(m_Api.m_LlvmBuildBinOp(m_Resources.m_Builder, Opcode(op), ValueOf(a), ValueOf(b), TemporaryName()));
}
auto LlvmSink::Fneg(IrType, Ref a) -> Ref
{
    return MakeRef(m_Api.m_LlvmBuildFNeg(m_Resources.m_Builder, ValueOf(a), TemporaryName()));
}
auto LlvmSink::Cast(Lowering::CastOp op, IrType, Ref operand, IrType to) -> Ref
{
    return MakeRef(
        m_Api.m_LlvmBuildCast(m_Resources.m_Builder, Opcode(op), ValueOf(operand), LlvmType(to), TemporaryName()));
}
auto LlvmSink::Extract(IrType, Ref aggregate, size_t index) -> Ref
{
    return MakeRef(m_Api.m_LlvmBuildExtractValue(m_Resources.m_Builder, ValueOf(aggregate),
                                                 static_cast<unsigned>(index), TemporaryName()));
}
auto LlvmSink::Insert(IrType, Ref aggregate, IrType, Ref element, size_t index) -> Ref
{
    return MakeRef(m_Api.m_LlvmBuildInsertValue(m_Resources.m_Builder, ValueOf(aggregate), ValueOf(element),
                                                static_cast<unsigned>(index), TemporaryName()));
}
auto LlvmSink::ExtractElement(IrType, Ref vector, Ref index) -> Ref
{
    return MakeRef(
        m_Api.m_LlvmBuildExtractElement(m_Resources.m_Builder, ValueOf(vector), ValueOf(index), TemporaryName()));
}
auto LlvmSink::InsertElement(IrType, Ref vector, Ref element, Ref index) -> Ref
{
    return MakeRef(m_Api.m_LlvmBuildInsertElement(m_Resources.m_Builder, ValueOf(vector), ValueOf(element),
                                                  ValueOf(index), TemporaryName()));
}
auto LlvmSink::Shuffle(IrType, Ref a, Ref b, IrType, const std::vector<uint32_t>& mask) -> Ref
{
    auto* i32 = m_Api.m_LlvmInt32TypeInContext(m_Context);
    std::vector<LLVMValueRef> lanes;
    lanes.reserve(mask.size());
    for (const auto k_Index : mask)
    {
        lanes.push_back(m_Api.m_LlvmConstInt(i32, k_Index, 0));
    }
    auto* constant = m_Api.m_LlvmConstVector(lanes.data(), static_cast<unsigned>(lanes.size()));
    return MakeRef(
        m_Api.m_LlvmBuildShuffleVector(m_Resources.m_Builder, ValueOf(a), ValueOf(b), constant, TemporaryName()));
}
auto LlvmSink::Phi(IrType ir, const std::vector<std::pair<Ref, std::string>>& incoming) -> Ref
{
    auto* built = m_Api.m_LlvmBuildPhi(m_Resources.m_Builder, LlvmType(ir), TemporaryName());
    std::vector<LLVMValueRef> values;
    std::vector<LLVMBasicBlockRef> blocks;
    values.reserve(incoming.size());
    blocks.reserve(incoming.size());
    for (const auto& [k_Operand, k_From] : incoming)
    {
        values.push_back(ValueOf(k_Operand));
        blocks.push_back(BlockFor(k_From));
    }
    m_Api.m_LlvmAddIncoming(built, values.data(), blocks.data(), static_cast<unsigned>(values.size()));
    return MakeRef(built);
}

} // namespace Agni
