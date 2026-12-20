#include "backend/llvm/llvm_sink.h"

#include <llvm-c/Core.h>
#include <llvm-c/Types.h>

#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "backend/llvm/llvm_api.h"
#include "backend/llvm/sink_support.h"
#include "lowering/builder.hpp"
#include "target.hpp"
#include "target/object_format.h"

namespace crux {

using lowering::Ref;

LlvmSink::LlvmSink(const LlvmApi& llvm, LLVMContextRef llvm_context,
                   const std::string& name, const TargetDescription& target,
                   bool keep_value_names)
    : api_(llvm),
      context_(llvm_context),
      resources_(llvm),
      keep_names_(keep_value_names) {
  codeview_ = std::string_view(target.os) == "windows";
  comdats_ = TripleHasComdats(target.llvm_triple);
  if (!keep_names_) {
    api_.LLVMContextSetDiscardValueNames(context_, 1);
  }
  resources_.module =
      api_.LLVMModuleCreateWithNameInContext(name.c_str(), context_);
  // Before the first instruction: alloca / load / store alignments come from it
  // (W4).
  api_.LLVMSetDataLayout(resources_.module, target.llvm_datalayout);
  api_.LLVMSetTarget(resources_.module, target.llvm_triple);
  resources_.builder = api_.LLVMCreateBuilderInContext(context_);
  resources_.frame_builder = api_.LLVMCreateBuilderInContext(context_);
  // The runtime preamble TextSink::finish prints: declared whether or not the
  // module calls it.
  auto* ptr = api_.LLVMPointerTypeInContext(context_, 0);
  auto* i32 = api_.LLVMIntTypeInContext(context_, 32);
  auto* i64 = api_.LLVMIntTypeInContext(context_, 64);
  auto* none = api_.LLVMVoidTypeInContext(context_);
  const auto declare_runtime = [&](const char* function_name,
                                   LLVMTypeRef result,
                                   std::vector<LLVMTypeRef> params) {
    return api_.LLVMAddFunction(
        resources_.module, function_name,
        api_.LLVMFunctionType(result, params.data(),
                              static_cast<unsigned>(params.size()), 0));
  };
  auto* panic = declare_runtime("crux_panic", none, {ptr, ptr, i32, i32});
  AddAttributes(panic, nullptr,
                static_cast<unsigned>(LLVMAttributeFunctionIndex),
                {{lowering::Attribute::Cold, lowering::Attribute::NoUnwind,
                  lowering::Attribute::NoReturn}});
  declare_runtime("crux_allocate", ptr, {i64, i64, ptr, ptr, i32, i32});
  declare_runtime("crux_deallocate", none, {ptr, i64, i64, ptr});
  declare_runtime("crux_note_drop", none, {ptr});
}
LlvmSink::~LlvmSink() { AdoptUnbegun(); }

LLVMModuleRef LlvmSink::TakeModule() { return resources_.TakeModule(); }

Ref LlvmSink::MakeRef(LLVMValueRef llvm_value, std::optional<bool> literal) {
  records_.push_back({llvm_value, literal});
  return Ref{&records_.back()};
}
Ref LlvmSink::MakeAddress(LLVMValueRef llvm_value) {
  auto made = MakeRef(llvm_value);
  records_.back().address = true;
  return made;
}
LLVMValueRef LlvmSink::ValueOf(Ref ref) const {
  if (!ref) {
    llvm_internal::SinkError("use of a null IR value");
  }
  return static_cast<const Record*>(ref.p)->value;
}
const char* LlvmSink::TemporaryName() {
  const auto number = temporary_++;
  if (!keep_names_) {
    return "";
  }
  name_buffer_ = "v" + std::to_string(number);
  return name_buffer_.c_str();
}
const char* LlvmSink::LocalName(const std::string& spelled) {
  if (!keep_names_) {
    return "";
  }
  name_buffer_ = llvm_internal::Unsigiled(spelled);
  return name_buffer_.c_str();
}

}  // namespace crux
