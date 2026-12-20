#include <llvm-c/Core.h>
#include <llvm-c/Types.h>

#include <algorithm>
#include <bit>
#include <cctype>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <sstream>
#include <string>
#include <vector>

#include "backend/llvm/LlvmSink.hpp"
#include "backend/llvm/SinkSupport.hpp"
#include "ir/Builder.hpp"

namespace Agni {

using Lowering::IrType;
using Lowering::IrTypeNode;
using Lowering::Ref;

LLVMTypeRef LlvmSink::LlvmType(IrType ir) {
  const IrTypeNode* node = ir.operator->();
  auto found = types_.find(node);
  if (found != types_.end()) {
    return found->second;
  }
  LLVMTypeRef built = nullptr;
  switch (node->kind) {
    case IrTypeNode::Void:
      built = api_.LLVMVoidTypeInContext(context_);
      break;
    case IrTypeNode::Int:
      built = api_.LLVMIntTypeInContext(context_, node->bits);
      break;
    case IrTypeNode::Float:
      built = api_.LLVMFloatTypeInContext(context_);
      break;
    case IrTypeNode::Double:
      built = api_.LLVMDoubleTypeInContext(context_);
      break;
    case IrTypeNode::Half:
      built = api_.LLVMHalfTypeInContext(context_);
      break;
    case IrTypeNode::BFloat:
      built = api_.LLVMBFloatTypeInContext(context_);
      break;
    case IrTypeNode::Ptr:
      built = api_.LLVMPointerTypeInContext(context_, 0);
      break;
    case IrTypeNode::Array:
      built = api_.LLVMArrayType2(LlvmType(node->element), node->length);
      break;
    case IrTypeNode::Vector:
      built = api_.LLVMVectorType(LlvmType(node->element),
                                  static_cast<unsigned>(node->length));
      break;
    case IrTypeNode::Struct:
      if (node->named) {
        // The body arrives with named_type (a recursive struct may name itself
        // through a pointer only, so the opaque type is enough until then).
        built = api_.LLVMStructCreateNamed(
            context_, llvm_internal::Unsigiled(node->spelling).c_str());
      } else {
        std::vector<LLVMTypeRef> fields;
        fields.reserve(node->fields.size());
        for (auto field : node->fields) {
          fields.push_back(LlvmType(field));
        }
        built = api_.LLVMStructTypeInContext(
            context_, fields.data(), static_cast<unsigned>(fields.size()), 0);
      }
      break;
  }
  types_.emplace(node, built);
  return built;
}
void LlvmSink::named_type(IrType named_struct, IrType struct_body) {
  std::vector<LLVMTypeRef> fields;
  fields.reserve(struct_body->fields.size());
  for (auto field : struct_body->fields) {
    fields.push_back(LlvmType(field));
  }
  api_.LLVMStructSetBody(LlvmType(named_struct), fields.data(),
                         static_cast<unsigned>(fields.size()), 0);
}

LLVMValueRef LlvmSink::FloatingValue(IrType ir, const std::string& bits) {
  // `0x` + the IEEE double's 16 hex digits (LLVM's spelling for float and
  // double alike; a float constant is a double that converts exactly). Checked
  // digit by digit: stoull would also take a sign, blanks or a second `0x`.
  if (bits.size() != 18 || bits.compare(0, 2, "0x") != 0 ||
      !std::all_of(bits.begin() + 2, bits.end(), [](char c) {
        return std::isxdigit(static_cast<unsigned char>(c)) != 0;
      })) {
    RecordError("floating constant " + bits);
    return api_.LLVMGetPoison(LlvmType(ir));
  }
  uint64_t pattern = 0;
  std::from_chars(bits.data() + 2, bits.data() + bits.size(), pattern, 16);
  if (ir->kind == IrTypeNode::Double) {
    // The exact bits: a signalling NaN stays signalling (ConstReal goes through
    // a double).
    return api_.LLVMConstFPFromBits(LlvmType(ir), &pattern);
  }
  // float: the double converts exactly except a signalling NaN, which the
  // conversion quiets (sNaN limit of ConstReal); lowering emits no float sNaN
  // constant.
  return api_.LLVMConstReal(LlvmType(ir), std::bit_cast<double>(pattern));
}
LLVMValueRef LlvmSink::InitValue(IrType ir, const Lowering::Init& init) {
  using Kind = Lowering::Init::Kind;
  switch (init.kind) {
    case Kind::Integer:
      return api_.LLVMConstIntOfString(LlvmType(ir), init.text.c_str(), 10);
    case Kind::Floating:
      return FloatingValue(ir, init.text);
    case Kind::Zero:
      return api_.LLVMConstNull(LlvmType(ir));
    case Kind::Bytes:
      // DontNullTerminate = 0: `[n+1 x i8]` with the NUL, as init_spelling
      // appends `\00`.
      return api_.LLVMConstStringInContext2(context_, init.text.data(),
                                            init.text.size(), 0);
    case Kind::Array: {
      std::vector<LLVMValueRef> elements;
      elements.reserve(init.elements.size());
      for (const auto& element : init.elements) {
        elements.push_back(InitValue(init.element, element));
      }
      return api_.LLVMConstArray2(LlvmType(init.element), elements.data(),
                                  elements.size());
    }
    case Kind::Address: {
      if (auto* g = api_.LLVMGetNamedGlobal(
              resources_.module, llvm_internal::Unsigiled(init.text).c_str())) {
        return g;
      }
      std::fprintf(stderr, "internal error: unknown global in initializer: %s\n",
                   init.text.c_str());
      std::abort();
    }
    case Kind::Struct: {
      std::vector<LLVMValueRef> fields;
      fields.reserve(init.elements.size());
      for (size_t i = 0; i < init.elements.size(); ++i) {
        fields.push_back(InitValue(init.element->fields[i], init.elements[i]));
      }
      if (init.element->named) {
        return api_.LLVMConstNamedStruct(LlvmType(init.element), fields.data(),
                                         static_cast<unsigned>(fields.size()));
      }
      return api_.LLVMConstStructInContext(
          context_, fields.data(), static_cast<unsigned>(fields.size()), 0);
    }
  }
  std::fputs("internal error: unknown initializer kind\n", stderr);
  std::abort();
}
Ref LlvmSink::global(const std::string& name, const std::string& linkage,
                     IrType ir, const Lowering::Init& init) {
  auto* variable = api_.LLVMAddGlobal(resources_.module, LlvmType(ir),
                                      llvm_internal::Unsigiled(name).c_str());
  api_.LLVMSetInitializer(variable, InitValue(ir, init));
  std::istringstream tokens(linkage);
  std::string token;
  while (tokens >> token) {
    if (token == "private") {
      api_.LLVMSetLinkage(variable, LLVMPrivateLinkage);
    } else if (token == "internal") {
      api_.LLVMSetLinkage(variable, LLVMInternalLinkage);
    } else if (token == "unnamed_addr") {
      api_.LLVMSetUnnamedAddress(variable, LLVMGlobalUnnamedAddr);
    } else if (token == "dllexport") {
      api_.LLVMSetDLLStorageClass(variable, LLVMDLLExportStorageClass);
    } else if (token == "constant") {
      api_.LLVMSetGlobalConstant(variable, 1);
    } else if (token == "global") {
      api_.LLVMSetGlobalConstant(variable, 0);
    } else {
      std::string message = "global " + name;
      message += " linkage token ";
      message += token;
      llvm_internal::SinkError(message);
    }
  }
  return MakeAddress(variable);
}
Lowering::Ref LlvmSink::external_global(const std::string& name,
                                        Lowering::IrType ir, bool dllimport) {
  auto* variable = api_.LLVMAddGlobal(resources_.module, LlvmType(ir),
                                      llvm_internal::Unsigiled(name).c_str());
  api_.LLVMSetLinkage(variable, LLVMExternalLinkage);
  if (dllimport) {
    api_.LLVMSetDLLStorageClass(variable, LLVMDLLImportStorageClass);
  }
  return MakeAddress(variable);
}

Lowering::Ref LlvmSink::static_storage(const std::string& name,
                                       Lowering::IrType ir,
                                       const Lowering::Init* init,
                                       bool writable, uint64_t align,
                                       Lowering::ThreadLocal tls) {
  auto* variable = api_.LLVMAddGlobal(resources_.module, LlvmType(ir),
                                      llvm_internal::Unsigiled(name).c_str());
  if (init) {
    api_.LLVMSetInitializer(variable, InitValue(ir, *init));
    api_.LLVMSetGlobalConstant(variable, writable ? 0 : 1);
  }
  api_.LLVMSetLinkage(variable, LLVMExternalLinkage);
  api_.LLVMSetVisibility(variable, LLVMHiddenVisibility);
  api_.LLVMSetAlignment(variable, static_cast<unsigned>(align));
  if (tls != Lowering::ThreadLocal::none) {
    api_.LLVMSetThreadLocalMode(variable,
                                tls == Lowering::ThreadLocal::local_exec
                                    ? LLVMLocalExecTLSModel
                                    : LLVMGeneralDynamicTLSModel);
  }
  return MakeAddress(variable);
}

}  // namespace Agni
