#include <llvm-c/Core.h>
#include <llvm-c/Types.h>

#include <cstring>
#include <string>
#include <utility>
#include <vector>

#include "backend/llvm/llvm_sink.h"
#include "backend/llvm/sink_support.h"
#include "lowering/builder.hpp"

namespace crux {

using lowering::IrType;
using lowering::Ref;

void LlvmSink::define(const std::string& linkage,
                      const lowering::Callee& callee,
                      const std::vector<lowering::Parameter>& parameter_list,
                      const lowering::Attributes& attributes) {
  current_ = FunctionFor(callee);
  if (resources_.di) {
    // A function without debug_function() (drop helper, fault) has no
    // subprogram: no position of another function may reach it.
    di_scopes_.clear();
    frame_location_ = nullptr;
    di_line_ = di_column_ = 0;
    api_.LLVMSetCurrentDebugLocation2(resources_.builder, nullptr);
    api_.LLVMSetCurrentDebugLocation2(resources_.frame_builder, nullptr);
  }
  if (linkage == "internal") {
    api_.LLVMSetLinkage(current_, LLVMInternalLinkage);
  } else if (linkage == "private") {
    api_.LLVMSetLinkage(current_, LLVMPrivateLinkage);
  } else if (linkage == "external") {
    // R6a.1 `export C fn`: external linkage, default visibility (the LLVM
    // default).
  } else if (linkage == "dllexport") {
    // RF2.a1: an `export C fn` of a Windows DLL.
    api_.LLVMSetDLLStorageClass(current_, LLVMDLLExportStorageClass);
  } else if (linkage == "hidden") {
    // A function other CGUs call (D34): external linkage (the default), hidden
    // visibility.
    api_.LLVMSetVisibility(current_, LLVMHiddenVisibility);
  } else if (linkage == "linkonce_odr hidden") {
    // A drop helper every CGU that needs it defines (D34): the linker keeps one
    // copy.
    api_.LLVMSetLinkage(current_, LLVMLinkOnceODRLinkage);
    api_.LLVMSetVisibility(current_, LLVMHiddenVisibility);
    if (comdats_) {
      api_.LLVMSetComdat(current_, api_.LLVMGetOrInsertComdat(
                                       resources_.module,
                                       lowering::symbol_of(callee).c_str()));
    }
  } else {
    llvm_internal::SinkError("define @" + lowering::symbol_of(callee) +
                             " linkage " + linkage);
  }
  AddAttributes(current_, nullptr,
                static_cast<unsigned>(LLVMAttributeFunctionIndex), attributes);
  parameters_.clear();
  unsigned index = 0;
  if (callee.sret) {
    auto* sret = api_.LLVMGetParam(current_, index++);
    const auto* spelled = LocalName("%ret");
    api_.LLVMSetValueName2(sret, spelled, std::strlen(spelled));
    parameters_["%ret"] = MakeRef(sret);
  }
  for (const auto& parameter_entry : parameter_list) {
    AddAttributes(current_, nullptr, index + 1, parameter_entry.attributes);
    auto* argument = api_.LLVMGetParam(current_, index++);
    const auto* spelled = LocalName(parameter_entry.name);
    api_.LLVMSetValueName2(argument, spelled, std::strlen(spelled));
    parameters_[parameter_entry.name] = MakeRef(argument);
  }
}
void LlvmSink::open(const std::string& name, IrType) {
  if (!current_) {
    llvm_internal::SinkError("body of @" + name +
                             " opened without a definition");
  }
  entry_ = api_.LLVMAppendBasicBlockInContext(context_, current_, "entry");
  api_.LLVMPositionBuilderAtEnd(resources_.builder, entry_);
  frame_end_ = nullptr;
  temporary_ = 0;
  labels_.clear();
  // The builder names the first block `entry` (FunctionBuilder::open); a phi or
  // branch may name it like any other label.
  labels_.emplace("entry", std::make_pair(entry_, true));
}
void LlvmSink::close() {
  for (const auto& [label, state] : labels_) {
    if (!state.second) {
      const auto message = "branch to %" + label + ", which never begins";
      AdoptUnbegun();
      llvm_internal::SinkError(message);
    }
  }
  current_ = nullptr;
  entry_ = nullptr;
  frame_end_ = nullptr;
  parameters_.clear();
  labels_.clear();
}
void LlvmSink::AdoptUnbegun() {
  if (!current_) {
    return;
  }
  // A label referenced but never begun is a detached block a terminator still
  // uses. Deleting it is unsafe (LLVMDeleteBasicBlock erases from a parent it
  // lacks, and the branch would dangle); owned by the function, it goes with
  // the module, which drops every use before freeing.
  for (auto& [label, state] : labels_) {
    if (!state.second) {
      api_.LLVMAppendExistingBasicBlock(current_, state.first);
      state.second = true;
    }
  }
}
LLVMBasicBlockRef LlvmSink::BlockFor(const std::string& label) {
  auto found = labels_.find(label);
  if (found == labels_.end()) {
    auto* created = api_.LLVMCreateBasicBlockInContext(
        context_, keep_names_ ? label.c_str() : "");
    found = labels_.emplace(label, std::make_pair(created, false)).first;
  }
  return found->second.first;
}
void LlvmSink::begin(const std::string& label) {
  auto* target = BlockFor(label);
  labels_[label].second = true;
  api_.LLVMAppendExistingBasicBlock(current_, target);
  api_.LLVMPositionBuilderAtEnd(resources_.builder, target);
}
Ref LlvmSink::parameter(const std::string& name) {
  auto found = parameters_.find(name);
  if (found == parameters_.end()) {
    llvm_internal::SinkError("no parameter " + name);
  }
  return found->second;
}
void LlvmSink::PositionFrame() {
  auto* next = frame_end_ ? api_.LLVMGetNextInstruction(frame_end_)
                          : api_.LLVMGetFirstInstruction(entry_);
  if (next) {
    api_.LLVMPositionBuilderBefore(resources_.frame_builder, next);
  } else {
    api_.LLVMPositionBuilderAtEnd(resources_.frame_builder, entry_);
  }
  if (resources_.di) {
    // Positioning before an instruction takes its location; slots keep the
    // declaration's.
    api_.LLVMSetCurrentDebugLocation2(resources_.frame_builder,
                                      frame_location_);
  }
}
Ref LlvmSink::frame_alloca(const std::string& slot, IrType ir) {
  PositionFrame();
  frame_end_ = api_.LLVMBuildAlloca(resources_.frame_builder, LlvmType(ir),
                                    LocalName(slot));
  return MakeRef(frame_end_);
}
void LlvmSink::frame_store(Ref stored, IrType, Ref dest) {
  PositionFrame();
  frame_end_ = api_.LLVMBuildStore(resources_.frame_builder, ValueOf(stored),
                                   ValueOf(dest));
}

}  // namespace crux
