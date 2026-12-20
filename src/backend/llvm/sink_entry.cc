#include <llvm-c/Core.h>
#include <llvm-c/Types.h>

#include <cstring>
#include <string>
#include <vector>

#include "backend/llvm/llvm_sink.h"
#include "lowering/builder.hpp"

namespace crux {

using lowering::IrTypeNode;

void LlvmSink::entry_point(const lowering::Callee& main,
                           const lowering::Attributes& attributes,
                           const lowering::StartupHooks& hooks) {
  if (resources_.di) {
    di_scopes_.clear();
    api_.LLVMSetCurrentDebugLocation2(resources_.builder, nullptr);
  }
  auto* i32 = api_.LLVMIntTypeInContext(context_, 32);
  auto* ptr = api_.LLVMPointerTypeInContext(context_, 0);
  LLVMTypeRef main_params[] = {i32, ptr};
  auto* entry_function = api_.LLVMAddFunction(
      resources_.module, "main",
      api_.LLVMFunctionType(i32,
                            hooks.takes_arguments() ? main_params : nullptr,
                            hooks.takes_arguments() ? 2 : 0, 0));
  AddAttributes(entry_function, nullptr,
                static_cast<unsigned>(LLVMAttributeFunctionIndex), attributes);
  api_.LLVMPositionBuilderAtEnd(
      resources_.builder,
      api_.LLVMAppendBasicBlockInContext(context_, entry_function, "entry"));
  // The shim calls Agni `main` (which has a subprogram): its own artificial one
  // gives the call a location, so the call stays valid when `main` is inlined
  // into it at O2.
  ArtificialSubprogram(entry_function, "main");
  // R6a.3 (D982 / D844): runtime/args.c hooks before `main`.
  const auto hook = [&](const char* name, LLVMValueRef* args, unsigned count) {
    auto* type = api_.LLVMFunctionType(api_.LLVMVoidTypeInContext(context_),
                                       main_params, count, 0);
    auto* target = api_.LLVMGetNamedFunction(resources_.module, name);
    if (!target) {
      target = api_.LLVMAddFunction(resources_.module, name, type);
    }
    api_.LLVMBuildCall2(resources_.builder, type, target, args, count, "");
  };
  if (hooks.takes_arguments()) {
    for (unsigned i = 0; i < 2; ++i) {
      const auto* spelled = LocalName(i == 0 ? "%argc" : "%argv");
      api_.LLVMSetValueName2(api_.LLVMGetParam(entry_function, i), spelled,
                             std::strlen(spelled));
    }
  }
  if (hooks.args) {
    LLVMValueRef args[] = {api_.LLVMGetParam(entry_function, 0),
                           api_.LLVMGetParam(entry_function, 1)};
    hook("crux_rt_set_args", args, 2);
  }
  if (hooks.ignore_sigpipe) {
    hook("crux_rt_ignore_sigpipe", nullptr, 0);
  }
  if (hooks.main_thread) {
    hook("crux_rt_record_main_thread", nullptr, 0);  // std::thread (D-R8.10)
  }
  if (hooks.executable) {
    hook("crux_rt_mark_executable", nullptr, 0);
  }
  if (!hooks.panic_hook.empty()) {
    LLVMTypeRef panic_params[] = {ptr};
    auto* void_type = api_.LLVMVoidTypeInContext(context_);
    auto* set_type = api_.LLVMFunctionType(void_type, panic_params, 1, 0);
    auto* set_target =
        api_.LLVMGetNamedFunction(resources_.module, "crux_rt_set_panic_hook");
    if (!set_target) {
      set_target = api_.LLVMAddFunction(resources_.module,
                                        "crux_rt_set_panic_hook", set_type);
    }
    auto* hook_target =
        api_.LLVMGetNamedFunction(resources_.module, hooks.panic_hook.c_str());
    if (!hook_target) {
      hook_target = api_.LLVMAddFunction(resources_.module,
                                         hooks.panic_hook.c_str(), set_type);
    }
    LLVMValueRef hook_arg = hook_target;
    api_.LLVMBuildCall2(resources_.builder, set_type, set_target, &hook_arg, 1,
                        "");
  }
  auto* callee = FunctionFor(main);
  auto* signature = api_.LLVMGlobalGetValueType(callee);
  const bool integer = main.result->kind == IrTypeNode::Int;
  const bool returns_status = integer && main.result->bits == 32;
  auto* status =
      api_.LLVMBuildCall2(resources_.builder, signature, callee, nullptr, 0,
                          returns_status ? LocalName("%status")
                          : integer      ? LocalName("%result")
                                         : "");
  if (integer && !returns_status) {
    // SO.2 (D-B4): any integer status, converted to the C `int` exit code.
    const auto* name = LocalName("%status");
    const auto op = main.result->bits > 32 ? LLVMTrunc
                    : hooks.signed_status  ? LLVMSExt
                                           : LLVMZExt;
    status = api_.LLVMBuildCast(resources_.builder, op, status, i32, name);
  }
  api_.LLVMBuildRet(resources_.builder,
                    integer ? status : api_.LLVMConstInt(i32, 0, 0));
}
void LlvmSink::test_entry_point(const std::vector<lowering::Callee>& tests,
                                const std::string& list,
                                const lowering::Attributes& attributes) {
  if (resources_.di) {
    di_scopes_.clear();
    api_.LLVMSetCurrentDebugLocation2(resources_.builder, nullptr);
  }
  auto* i32 = api_.LLVMIntTypeInContext(context_, 32);
  auto* i64 = api_.LLVMIntTypeInContext(context_, 64);
  auto* ptr = api_.LLVMPointerTypeInContext(context_, 0);
  const auto constant_global = [&](const char* name, LLVMTypeRef global_type,
                                   LLVMValueRef value) {
    auto* variable = api_.LLVMAddGlobal(resources_.module, global_type, name);
    api_.LLVMSetInitializer(variable, value);
    api_.LLVMSetLinkage(variable, LLVMPrivateLinkage);
    api_.LLVMSetUnnamedAddress(variable, LLVMGlobalUnnamedAddr);
    api_.LLVMSetGlobalConstant(variable, 1);
    return variable;
  };
  std::vector<LLVMValueRef> functions;
  functions.reserve(tests.size());
  for (const auto& test : tests) {
    functions.push_back(FunctionFor(test));
  }
  auto* table_type = api_.LLVMArrayType2(ptr, functions.size());
  auto* table = constant_global(
      ".test.table", table_type,
      functions.empty()
          ? api_.LLVMConstNull(table_type)
          : api_.LLVMConstArray2(ptr, functions.data(), functions.size()));
  auto* text = constant_global(
      ".test.list",
      api_.LLVMArrayType2(api_.LLVMIntTypeInContext(context_, 8),
                          list.size() + 1),
      api_.LLVMConstStringInContext2(context_, list.data(), list.size(), 0));
  LLVMTypeRef runner_params[] = {i32, ptr, i64, ptr, ptr};
  auto* runner_type = api_.LLVMFunctionType(i32, runner_params, 5, 0);
  auto* runner =
      api_.LLVMAddFunction(resources_.module, "crux_test_main", runner_type);
  LLVMTypeRef main_params[] = {i32, ptr};
  auto* shim = api_.LLVMAddFunction(
      resources_.module, "main", api_.LLVMFunctionType(i32, main_params, 2, 0));
  AddAttributes(shim, nullptr,
                static_cast<unsigned>(LLVMAttributeFunctionIndex), attributes);
  api_.LLVMPositionBuilderAtEnd(
      resources_.builder,
      api_.LLVMAppendBasicBlockInContext(context_, shim, "entry"));
  ArtificialSubprogram(shim, "main");
  for (unsigned i = 0; i < 2; ++i) {
    const auto* spelled = LocalName(i == 0 ? "%argc" : "%argv");
    api_.LLVMSetValueName2(api_.LLVMGetParam(shim, i), spelled,
                           std::strlen(spelled));
  }
  LLVMValueRef args[] = {api_.LLVMGetParam(shim, 0), api_.LLVMGetParam(shim, 1),
                         api_.LLVMConstInt(i64, tests.size(), 0), table, text};
  auto* status = api_.LLVMBuildCall2(resources_.builder, runner_type, runner,
                                     args, 5, LocalName("%status"));
  api_.LLVMBuildRet(resources_.builder, status);
}
void LlvmSink::bench_entry_point(const std::vector<lowering::Callee>& benches,
                                 const std::string& list,
                                 const lowering::Attributes& attributes) {
  if (resources_.di) {
    di_scopes_.clear();
    api_.LLVMSetCurrentDebugLocation2(resources_.builder, nullptr);
  }
  auto* i32 = api_.LLVMIntTypeInContext(context_, 32);
  auto* i64 = api_.LLVMIntTypeInContext(context_, 64);
  auto* ptr = api_.LLVMPointerTypeInContext(context_, 0);
  const auto constant_global = [&](const char* name, LLVMTypeRef global_type,
                                   LLVMValueRef val) {
    auto* variable = api_.LLVMAddGlobal(resources_.module, global_type, name);
    api_.LLVMSetInitializer(variable, val);
    api_.LLVMSetLinkage(variable, LLVMPrivateLinkage);
    api_.LLVMSetUnnamedAddress(variable, LLVMGlobalUnnamedAddr);
    api_.LLVMSetGlobalConstant(variable, 1);
    return variable;
  };
  std::vector<LLVMValueRef> functions;
  functions.reserve(benches.size());
  for (const auto& bench : benches) {
    functions.push_back(FunctionFor(bench));
  }
  auto* table_type = api_.LLVMArrayType2(ptr, functions.size());
  auto* table = constant_global(
      ".bench.table", table_type,
      functions.empty()
          ? api_.LLVMConstNull(table_type)
          : api_.LLVMConstArray2(ptr, functions.data(), functions.size()));
  auto* text = constant_global(
      ".bench.list",
      api_.LLVMArrayType2(api_.LLVMIntTypeInContext(context_, 8),
                          list.size() + 1),
      api_.LLVMConstStringInContext2(context_, list.data(), list.size(), 0));
  LLVMTypeRef runner_params[] = {i32, ptr, i64, ptr, ptr};
  auto* runner_type = api_.LLVMFunctionType(i32, runner_params, 5, 0);
  auto* runner =
      api_.LLVMAddFunction(resources_.module, "crux_bench_main", runner_type);
  LLVMTypeRef main_params[] = {i32, ptr};
  auto* shim = api_.LLVMAddFunction(
      resources_.module, "main", api_.LLVMFunctionType(i32, main_params, 2, 0));
  AddAttributes(shim, nullptr,
                static_cast<unsigned>(LLVMAttributeFunctionIndex), attributes);
  api_.LLVMPositionBuilderAtEnd(
      resources_.builder,
      api_.LLVMAppendBasicBlockInContext(context_, shim, "entry"));
  ArtificialSubprogram(shim, "main");
  for (unsigned i = 0; i < 2; ++i) {
    const auto* spelled = LocalName(i == 0 ? "%argc" : "%argv");
    api_.LLVMSetValueName2(api_.LLVMGetParam(shim, i), spelled,
                           std::strlen(spelled));
  }
  LLVMValueRef args[] = {api_.LLVMGetParam(shim, 0), api_.LLVMGetParam(shim, 1),
                         api_.LLVMConstInt(i64, benches.size(), 0), table,
                         text};
  auto* status = api_.LLVMBuildCall2(resources_.builder, runner_type, runner,
                                     args, 5, LocalName("%status"));
  api_.LLVMBuildRet(resources_.builder, status);
}
void LlvmSink::fuzz_entry_point(const lowering::Callee& target,
                                const lowering::Attributes& attributes) {
  if (resources_.di) {
    di_scopes_.clear();
    api_.LLVMSetCurrentDebugLocation2(resources_.builder, nullptr);
  }
  auto* i32 = api_.LLVMIntTypeInContext(context_, 32);
  LLVMTypeRef params[] = {api_.LLVMPointerTypeInContext(context_, 0),
                          api_.LLVMIntTypeInContext(context_, 64)};
  auto* shim = api_.LLVMAddFunction(resources_.module, "LLVMFuzzerTestOneInput",
                                    api_.LLVMFunctionType(i32, params, 2, 0));
  AddAttributes(shim, nullptr,
                static_cast<unsigned>(LLVMAttributeFunctionIndex), attributes);
  api_.LLVMPositionBuilderAtEnd(
      resources_.builder,
      api_.LLVMAppendBasicBlockInContext(context_, shim, "entry"));
  // As for `main`: an artificial subprogram keeps the call located when the
  // target inlines.
  ArtificialSubprogram(shim, "LLVMFuzzerTestOneInput");
  for (unsigned i = 0; i < 2; ++i) {
    const auto* spelled = LocalName(i == 0 ? "%data" : "%size");
    api_.LLVMSetValueName2(api_.LLVMGetParam(shim, i), spelled,
                           std::strlen(spelled));
  }
  auto* callee = FunctionFor(target);
  LLVMValueRef args[] = {api_.LLVMGetParam(shim, 0),
                         api_.LLVMGetParam(shim, 1)};
  auto* call_inst = api_.LLVMBuildCall2(resources_.builder,
                                        api_.LLVMGlobalGetValueType(callee),
                                        callee, args, 2, "");
  AddSignatureAttributes(nullptr, call_inst, target);
  api_.LLVMBuildRet(resources_.builder, api_.LLVMConstInt(i32, 0, 0));
}

}  // namespace crux
