#include <llvm-c/Core.h>
#include <llvm-c/Types.h>

#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "backend/llvm/LlvmSink.hpp"
#include "ir/Builder.hpp"

namespace Agni
{

using Lowering::IrType;
using Lowering::IrTypeNode;
using Lowering::Ref;

auto LlvmSink::Call(const Lowering::Callee& callee, const std::vector<Ref>& arguments, Ref sret) -> Ref
{
    auto* target = FunctionFor(callee);
    LLVMValueRef smallOps[16];
    std::vector<LLVMValueRef> heapOps;
    const size_t k_Total = arguments.size() + (callee.m_Sret ? 1 : 0);
    LLVMValueRef* opData = smallOps;
    if (k_Total > std::size(smallOps))
    {
        heapOps.resize(k_Total);
        opData = heapOps.data();
    }
    size_t idx = 0;
    if (callee.m_Sret)
    {
        opData[idx++] = ValueOf(sret);
    }
    for (const auto k_Argument : arguments)
    {
        opData[idx++] = ValueOf(k_Argument);
    }
    const bool k_None = callee.m_Result->m_Kind == IrTypeNode::Kind::Void;
    // A void call takes no name (W2) and, as in TextSink, no temporary number.
    auto* built = m_Api.m_LlvmBuildCall2(m_Resources.m_Builder, m_Api.m_LlvmGlobalGetValueType(target), target, opData,
                                         static_cast<unsigned>(k_Total), k_None ? "" : TemporaryName());
    AddSignatureAttributes(nullptr, built, callee);
    if (k_None)
    {
        return {};
    }
    return MakeRef(built);
}

auto LlvmSink::CallIndirect(const Lowering::Callee& callee, Ref target, const std::vector<Ref>& arguments, Ref sret)
    -> Ref
{
    std::vector<LLVMTypeRef> params;
    params.reserve(callee.m_Params.size() + 1);
    if (callee.m_Sret)
    {
        params.push_back(m_Api.m_LlvmPointerTypeInContext(m_Context, 0));
    }
    const size_t k_Count = callee.m_Variadic ? callee.m_Fixed : callee.m_Params.size();
    for (size_t i = 0; i < k_Count; ++i)
    {
        params.push_back(LlvmType(callee.m_Params[i]));
    }
    auto* signature = m_Api.m_LlvmFunctionType(LlvmType(callee.m_Result), params.data(),
                                               static_cast<unsigned>(params.size()), callee.m_Variadic ? 1 : 0);
    std::vector<LLVMValueRef> operands;
    operands.reserve(arguments.size() + 1);
    if (callee.m_Sret)
    {
        operands.push_back(ValueOf(sret));
    }
    for (const auto k_Argument : arguments)
    {
        operands.push_back(ValueOf(k_Argument));
    }
    const bool k_None = callee.m_Result->m_Kind == IrTypeNode::Kind::Void;
    auto* built = m_Api.m_LlvmBuildCall2(m_Resources.m_Builder, signature, ValueOf(target), operands.data(),
                                         static_cast<unsigned>(operands.size()), k_None ? "" : TemporaryName());
    AddSignatureAttributes(nullptr, built, callee);
    if (k_None)
    {
        return {};
    }
    return MakeRef(built);
}
auto LlvmSink::FunctionAddress(const Lowering::Callee& callee) -> Ref
{
    return MakeAddress(FunctionFor(callee));
}
auto LlvmSink::Vtable(const std::string& name, bool comdat, const std::vector<Lowering::Callee>& slots,
                      const std::vector<uint64_t>& words) -> Ref
{
    auto* ptr = m_Api.m_LlvmPointerTypeInContext(m_Context, 0);
    std::vector<LLVMValueRef> entries;
    entries.reserve(slots.size() + words.size());
    for (const auto& slot : slots)
    {
        entries.push_back(slot.m_Name.empty() ? m_Api.m_LlvmConstNull(ptr) : FunctionFor(slot));
    }
    auto* i64 = m_Api.m_LlvmIntTypeInContext(m_Context, 64);
    for (const auto k_Word : words)
    {
        entries.push_back(m_Api.m_LlvmConstIntToPtr(m_Api.m_LlvmConstInt(i64, k_Word, 0), ptr));
    }
    auto* tableType = m_Api.m_LlvmArrayType2(ptr, entries.size());
    auto* variable = m_Api.m_LlvmAddGlobal(m_Resources.m_Module, tableType, name.c_str());
    m_Api.m_LlvmSetInitializer(variable, entries.empty()
                                             ? m_Api.m_LlvmConstNull(tableType)
                                             : m_Api.m_LlvmConstArray2(ptr, entries.data(), entries.size()));
    m_Api.m_LlvmSetGlobalConstant(variable, 1);
    if (comdat)
    {
        m_Api.m_LlvmSetLinkage(variable, LLVMLinkOnceODRLinkage);
        m_Api.m_LlvmSetVisibility(variable, LLVMHiddenVisibility);
        if (m_Comdats)
        {
            m_Api.m_LlvmSetComdat(variable, m_Api.m_LlvmGetOrInsertComdat(m_Resources.m_Module, name.c_str()));
        }
    }
    else
    {
        m_Api.m_LlvmSetLinkage(variable, LLVMInternalLinkage);
    }
    return MakeAddress(variable);
}
void LlvmSink::Br(const std::string& target)
{
    m_Api.m_LlvmBuildBr(m_Resources.m_Builder, BlockFor(target));
}
void LlvmSink::CondBr(Ref condition, const std::string& yes, const std::string& no)
{
    m_Api.m_LlvmBuildCondBr(m_Resources.m_Builder, ValueOf(condition), BlockFor(yes), BlockFor(no));
}
void LlvmSink::CondBrWeighted(Ref condition, const std::string& yes, const std::string& no, uint32_t yesWeight,
                              uint32_t noWeight)
{
    auto* branch = m_Api.m_LlvmBuildCondBr(m_Resources.m_Builder, ValueOf(condition), BlockFor(yes), BlockFor(no));
    auto& mdValue = m_BranchWeights[{yesWeight, noWeight}];
    if (!mdValue)
    {
        if (m_ProfKind == 0)
        {
            m_ProfKind = m_Api.m_LlvmGetMdKindIdInContext(m_Context, "prof", 4);
        }
        auto* i32 = m_Api.m_LlvmIntTypeInContext(m_Context, 32);
        auto* tag = m_Api.m_LlvmmdStringInContext2(m_Context, "branch_weights", 14);
        auto* tw = m_Api.m_LlvmValueAsMetadata(m_Api.m_LlvmConstInt(i32, yesWeight, 0));
        auto* fw = m_Api.m_LlvmValueAsMetadata(m_Api.m_LlvmConstInt(i32, noWeight, 0));
        LLVMMetadataRef operands[] = {tag, tw, fw};
        mdValue = m_Api.m_LlvmMetadataAsValue(m_Context, m_Api.m_LlvmmdNodeInContext2(m_Context, operands, 3));
    }
    m_Api.m_LlvmSetMetadata(branch, m_ProfKind, mdValue);
}
void LlvmSink::Switch(IrType, Ref operand, const std::string& otherwise,
                      const std::vector<std::pair<Ref, std::string>>& cases)
{
    auto* built = m_Api.m_LlvmBuildSwitch(m_Resources.m_Builder, ValueOf(operand), BlockFor(otherwise),
                                          static_cast<unsigned>(cases.size()));
    for (const auto& [k_Match, k_Target] : cases)
    {
        m_Api.m_LlvmAddCase(built, ValueOf(k_Match), BlockFor(k_Target));
    }
}
void LlvmSink::Ret(IrType, Ref returned)
{
    m_Api.m_LlvmBuildRet(m_Resources.m_Builder, ValueOf(returned));
}
void LlvmSink::RetVoid()
{
    m_Api.m_LlvmBuildRetVoid(m_Resources.m_Builder);
}
void LlvmSink::Unreachable()
{
    m_Api.m_LlvmBuildUnreachable(m_Resources.m_Builder);
}

} // namespace Agni
