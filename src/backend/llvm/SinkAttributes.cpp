#include <llvm-c/Core.h>
#include <llvm-c/Types.h>

#include <cstddef>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

#include "backend/llvm/LlvmSink.hpp"
#include "backend/llvm/SinkSupport.hpp"
#include "ir/Builder.hpp"

namespace Agni {

unsigned LlvmSink::AttributeKind(const char* name) {
  const std::string_view sv(name);
  auto found = attribute_kinds_.find(sv);
  if (found == attribute_kinds_.end()) {
    const unsigned kind = api_.LLVMGetEnumAttributeKindForName(name, sv.size());
    // 0 = no such attribute in this LLVM: record the error instead of dropping
    // it silently.
    if (kind == 0) {
      RecordError(std::string("LLVM has no attribute ") + name);
      return 0;
    }
    found = attribute_kinds_.emplace(std::string(sv), kind).first;
  }
  return found->second;
}
LLVMAttributeRef LlvmSink::NamedAttribute(const char* name) {
  const unsigned kind = AttributeKind(name);
  return kind == 0 ? nullptr : api_.LLVMCreateEnumAttribute(context_, kind, 0);
}
LLVMAttributeRef LlvmSink::EnumAttribute(Lowering::Attribute attribute) {
  const auto idx = static_cast<size_t>(attribute);
  if (idx < enum_attr_cache_.size() && enum_attr_cache_[idx]) {
    return enum_attr_cache_[idx];
  }
  // captures(none) is the integer attribute `captures` with CaptureInfo::none()
  // = 0.
  LLVMAttributeRef attr = nullptr;
  if (attribute == Lowering::Attribute::CapturesNone) {
    const unsigned kind = AttributeKind("captures");
    attr =
        kind == 0 ? nullptr : api_.LLVMCreateEnumAttribute(context_, kind, 0);
  } else {
    attr = NamedAttribute(Lowering::text(attribute));
  }
  if (attr && idx < enum_attr_cache_.size()) {
    enum_attr_cache_[idx] = attr;
  }
  return attr;
}
void LlvmSink::AddAttributes(LLVMValueRef function_value,
                             LLVMValueRef call_value, unsigned index,
                             const Lowering::Attributes& attributes) {
  if (attributes.empty()) {
    return;
  }
  const auto add = [&](LLVMAttributeRef attribute) {
    if (!attribute) {
      return;
    }
    if (call_value) {
      api_.LLVMAddCallSiteAttribute(call_value, index, attribute);
    } else {
      api_.LLVMAddAttributeAtIndex(function_value, index, attribute);
    }
  };
  for (auto kind : attributes.kinds) {
    add(EnumAttribute(kind));
  }
  for (const auto& [key, text] : attributes.strings) {
    add(api_.LLVMCreateStringAttribute(
        context_, key.data(), static_cast<unsigned>(key.size()), text.data(),
        static_cast<unsigned>(text.size())));
  }
  if (attributes.byval) {
    if (attr_byval_ == 0) {
      attr_byval_ = AttributeKind("byval");
    }
    if (attr_align_ == 0) {
      attr_align_ = AttributeKind("align");
    }
    add(api_.LLVMCreateTypeAttribute(context_, attr_byval_,
                                     LlvmType(attributes.byval)));
    add(api_.LLVMCreateEnumAttribute(context_, attr_align_,
                                     attributes.byval_align));
  }
  if (attributes.stack_align != 0) {
    if (attr_alignstack_ == 0) {
      attr_alignstack_ = AttributeKind("alignstack");
    }
    add(api_.LLVMCreateEnumAttribute(context_, attr_alignstack_,
                                     attributes.stack_align));
  }
  if (attributes.align != 0) {
    if (attr_align_ == 0) {
      attr_align_ = AttributeKind("align");
    }
    add(api_.LLVMCreateEnumAttribute(context_, attr_align_, attributes.align));
  }
  if (attributes.dereferenceable != 0) {
    if (attr_deref_ == 0) {
      attr_deref_ = AttributeKind("dereferenceable");
    }
    add(api_.LLVMCreateEnumAttribute(context_, attr_deref_,
                                     attributes.dereferenceable));
  }
}
void LlvmSink::AddSignatureAttributes(LLVMValueRef function_value,
                                      LLVMValueRef call_value,
                                      const Lowering::Callee& callee) {
  AddAttributes(function_value, call_value, LLVMAttributeReturnIndex,
                callee.result_attributes);
  if (callee.call_conv != 0) {
    // H6.1: a foreign convention other than the target's C (abi_call_conv), on
    // the definition / declaration and on every call, as TextSink prints it.
    if (call_value) {
      api_.LLVMSetInstructionCallConv(call_value, callee.call_conv);
    } else {
      api_.LLVMSetFunctionCallConv(function_value, callee.call_conv);
    }
  }
  const unsigned first = callee.sret ? 2 : 1;
  if (callee.sret) {
    if (attr_sret_ == 0) {
      attr_sret_ = AttributeKind("sret");
    }
    auto* noalias = EnumAttribute(Lowering::Attribute::NoAlias);
    auto* sret = api_.LLVMCreateTypeAttribute(context_, attr_sret_,
                                              LlvmType(callee.sret));
    if (call_value) {
      api_.LLVMAddCallSiteAttribute(call_value, 1, noalias);
      api_.LLVMAddCallSiteAttribute(call_value, 1, sret);
    } else {
      api_.LLVMAddAttributeAtIndex(function_value, 1, noalias);
      api_.LLVMAddAttributeAtIndex(function_value, 1, sret);
    }
    if (!callee.sret_attributes.empty()) {
      AddAttributes(function_value, call_value, 1, callee.sret_attributes);
    }
  }
  for (size_t i = 0; i < callee.param_attributes.size(); ++i) {
    if (!callee.param_attributes[i].empty()) {
      AddAttributes(function_value, call_value,
                    first + static_cast<unsigned>(i),
                    callee.param_attributes[i]);
    }
  }
}
LLVMValueRef LlvmSink::FunctionFor(const Lowering::Callee& callee) {
  const std::string& sym = Lowering::symbol_of(callee);
  if (const auto it = functions_by_name_.find(sym);
      it != functions_by_name_.end()) {
    return it->second;
  }
  if (auto* found = api_.LLVMGetNamedFunction(resources_.module, sym.c_str())) {
    functions_by_name_.emplace(sym, found);
    return found;
  }
  LLVMTypeRef small_params[16];
  std::vector<LLVMTypeRef> heap_params;
  const size_t count = callee.variadic ? callee.fixed : callee.params.size();
  const size_t total = count + (callee.sret ? 1 : 0);
  LLVMTypeRef* param_data = small_params;
  if (total > std::size(small_params)) {
    heap_params.resize(total);
    param_data = heap_params.data();
  }
  size_t idx = 0;
  if (callee.sret) {
    param_data[idx++] = api_.LLVMPointerTypeInContext(context_, 0);
  }
  // H9.1a: a variadic declares only its fixed params (`i32 (ptr, ...)`).
  for (size_t i = 0; i < count; ++i) {
    param_data[idx++] = LlvmType(callee.params[i]);
  }
  auto* signature = api_.LLVMFunctionType(LlvmType(callee.result), param_data,
                                          static_cast<unsigned>(total),
                                          callee.variadic ? 1 : 0);
  auto* created =
      api_.LLVMAddFunction(resources_.module, sym.c_str(), signature);
  AddSignatureAttributes(created, nullptr, callee);
  functions_by_name_.emplace(sym, created);
  return created;
}
void LlvmSink::declare(const Lowering::Callee& callee) { FunctionFor(callee); }
void LlvmSink::declare_external(const Lowering::Callee& callee) {
  // Hidden implies dso_local (GlobalValue::isImplicitDSOLocal): a direct call,
  // never the GOT. R6a.1: a foreign (`extern C`) symbol may live in a shared
  // library: default visibility.
  auto* declared = FunctionFor(callee);
  if (!callee.foreign) {
    api_.LLVMSetVisibility(declared, LLVMHiddenVisibility);
  }
}

}  // namespace Agni
