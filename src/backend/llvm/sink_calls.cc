#include <llvm-c/Core.h>
#include <llvm-c/Types.h>

#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "backend/llvm/llvm_sink.h"
#include "lowering/builder.hpp"

namespace crux {

using lowering::IrType;
using lowering::IrTypeNode;
using lowering::Ref;

Ref LlvmSink::call(const lowering::Callee& callee,
                   const std::vector<Ref>& arguments, Ref sret) {
  auto* target = FunctionFor(callee);
  LLVMValueRef small_ops[16];
  std::vector<LLVMValueRef> heap_ops;
  const size_t total = arguments.size() + (callee.sret ? 1 : 0);
  LLVMValueRef* op_data = small_ops;
  if (total > std::size(small_ops)) {
    heap_ops.resize(total);
    op_data = heap_ops.data();
  }
  size_t idx = 0;
  if (callee.sret) {
    op_data[idx++] = ValueOf(sret);
  }
  for (auto argument : arguments) {
    op_data[idx++] = ValueOf(argument);
  }
  const bool none = callee.result->kind == IrTypeNode::Void;
  // A void call takes no name (W2) and, as in TextSink, no temporary number.
  auto* built = api_.LLVMBuildCall2(
      resources_.builder, api_.LLVMGlobalGetValueType(target), target, op_data,
      static_cast<unsigned>(total), none ? "" : TemporaryName());
  AddSignatureAttributes(nullptr, built, callee);
  if (none) {
    return {};
  }
  return MakeRef(built);
}

Ref LlvmSink::call_indirect(const lowering::Callee& callee, Ref target,
                            const std::vector<Ref>& arguments, Ref sret) {
  std::vector<LLVMTypeRef> params;
  params.reserve(callee.params.size() + 1);
  if (callee.sret) {
    params.push_back(api_.LLVMPointerTypeInContext(context_, 0));
  }
  const size_t count = callee.variadic ? callee.fixed : callee.params.size();
  for (size_t i = 0; i < count; ++i) {
    params.push_back(LlvmType(callee.params[i]));
  }
  auto* signature = api_.LLVMFunctionType(
      LlvmType(callee.result), params.data(),
      static_cast<unsigned>(params.size()), callee.variadic ? 1 : 0);
  std::vector<LLVMValueRef> operands;
  operands.reserve(arguments.size() + 1);
  if (callee.sret) {
    operands.push_back(ValueOf(sret));
  }
  for (auto argument : arguments) {
    operands.push_back(ValueOf(argument));
  }
  const bool none = callee.result->kind == IrTypeNode::Void;
  auto* built = api_.LLVMBuildCall2(
      resources_.builder, signature, ValueOf(target), operands.data(),
      static_cast<unsigned>(operands.size()), none ? "" : TemporaryName());
  AddSignatureAttributes(nullptr, built, callee);
  if (none) {
    return {};
  }
  return MakeRef(built);
}
Ref LlvmSink::function_address(const lowering::Callee& callee) {
  return MakeAddress(FunctionFor(callee));
}
Ref LlvmSink::vtable(const std::string& name, bool comdat,
                     const std::vector<lowering::Callee>& slots,
                     const std::vector<uint64_t>& words) {
  auto* ptr = api_.LLVMPointerTypeInContext(context_, 0);
  std::vector<LLVMValueRef> entries;
  entries.reserve(slots.size() + words.size());
  for (const auto& slot : slots) {
    entries.push_back(slot.name.empty() ? api_.LLVMConstNull(ptr)
                                        : FunctionFor(slot));
  }
  auto* i64 = api_.LLVMIntTypeInContext(context_, 64);
  for (const auto word : words) {
    entries.push_back(
        api_.LLVMConstIntToPtr(api_.LLVMConstInt(i64, word, 0), ptr));
  }
  auto* table_type = api_.LLVMArrayType2(ptr, entries.size());
  auto* variable =
      api_.LLVMAddGlobal(resources_.module, table_type, name.c_str());
  api_.LLVMSetInitializer(
      variable, entries.empty() ? api_.LLVMConstNull(table_type)
                                : api_.LLVMConstArray2(ptr, entries.data(),
                                                       entries.size()));
  api_.LLVMSetGlobalConstant(variable, 1);
  if (comdat) {
    api_.LLVMSetLinkage(variable, LLVMLinkOnceODRLinkage);
    api_.LLVMSetVisibility(variable, LLVMHiddenVisibility);
    if (comdats_) {
      api_.LLVMSetComdat(variable, api_.LLVMGetOrInsertComdat(resources_.module,
                                                              name.c_str()));
    }
  } else {
    api_.LLVMSetLinkage(variable, LLVMInternalLinkage);
  }
  return MakeAddress(variable);
}
void LlvmSink::br(const std::string& target) {
  api_.LLVMBuildBr(resources_.builder, BlockFor(target));
}
void LlvmSink::cond_br(Ref condition, const std::string& yes,
                       const std::string& no) {
  api_.LLVMBuildCondBr(resources_.builder, ValueOf(condition), BlockFor(yes),
                       BlockFor(no));
}
void LlvmSink::cond_br_weighted(Ref condition, const std::string& yes,
                                const std::string& no, uint32_t yes_weight,
                                uint32_t no_weight) {
  auto* branch = api_.LLVMBuildCondBr(resources_.builder, ValueOf(condition),
                                      BlockFor(yes), BlockFor(no));
  auto& md_value = branch_weights_[{yes_weight, no_weight}];
  if (!md_value) {
    if (prof_kind_ == 0) {
      prof_kind_ = api_.LLVMGetMDKindIDInContext(context_, "prof", 4);
    }
    auto* i32 = api_.LLVMIntTypeInContext(context_, 32);
    auto* tag = api_.LLVMMDStringInContext2(context_, "branch_weights", 14);
    auto* tw = api_.LLVMValueAsMetadata(api_.LLVMConstInt(i32, yes_weight, 0));
    auto* fw = api_.LLVMValueAsMetadata(api_.LLVMConstInt(i32, no_weight, 0));
    LLVMMetadataRef operands[] = {tag, tw, fw};
    md_value = api_.LLVMMetadataAsValue(
        context_, api_.LLVMMDNodeInContext2(context_, operands, 3));
  }
  api_.LLVMSetMetadata(branch, prof_kind_, md_value);
}
void LlvmSink::switch_(IrType, Ref operand, const std::string& otherwise,
                       const std::vector<std::pair<Ref, std::string>>& cases) {
  auto* built = api_.LLVMBuildSwitch(resources_.builder, ValueOf(operand),
                                     BlockFor(otherwise),
                                     static_cast<unsigned>(cases.size()));
  for (const auto& [match, target] : cases) {
    api_.LLVMAddCase(built, ValueOf(match), BlockFor(target));
  }
}
void LlvmSink::ret(IrType, Ref returned) {
  api_.LLVMBuildRet(resources_.builder, ValueOf(returned));
}
void LlvmSink::ret_void() { api_.LLVMBuildRetVoid(resources_.builder); }
void LlvmSink::unreachable() { api_.LLVMBuildUnreachable(resources_.builder); }

}  // namespace crux
