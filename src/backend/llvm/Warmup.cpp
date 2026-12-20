#include <llvm-c/Core.h>
#include <llvm-c/DebugInfo.h>
#include <llvm-c/Types.h>

#include <cstring>
#include <mutex>
#include <string>
#include <string_view>

#include "backend/llvm/Emit.hpp"
#include "backend/llvm/LlvmApi.hpp"
#include "backend/llvm/Ownership.hpp"
#include "backend/llvm/Targets.hpp"
#include "support/ToolName.hpp"

namespace Agni {

void WarmLlvmParallelEmit(const EmitOptions& options, LlvmPoolPolicy pool) {
  if (options.triple.find("windows") != std::string::npos) {
    return;
  }
  static std::once_flag once;
  std::call_once(once, [&] {
    const auto api_res = TryGetLlvmApi();
    if (!api_res) {
      return;
    }
    const LlvmApi& api = **api_res;
    if (!InitializeLlvmTarget(options.triple)) {
      return;
    }
    const OwnedLlvm context(api.LLVMContextCreate(), api.LLVMContextDispose);
    const OwnedLlvm module(
        api.LLVMModuleCreateWithNameInContext("__crux_warm", context.handle),
        api.LLVMDisposeModule);
    auto* i32 = api.LLVMInt32TypeInContext(context.handle);
    const auto add_flag = [&](const char* key, unsigned long long value) {
      api.LLVMAddModuleFlag(
          module.handle, LLVMModuleFlagBehaviorWarning, key, std::strlen(key),
          api.LLVMValueAsMetadata(api.LLVMConstInt(i32, value, 0)));
    };
    add_flag("Dwarf Version", 5);
    add_flag("Debug Info Version", api.LLVMDebugMetadataVersion());

    const OwnedLlvm di(api.LLVMCreateDIBuilder(module.handle),
                       api.LLVMDisposeDIBuilder);
    static constexpr std::string_view kFileName = "warm.agni";
    static constexpr std::string_view kDirName = ".";
    static constexpr std::string_view kProducer = k_ToolName;
    auto* di_file = api.LLVMDIBuilderCreateFile(
        di.handle, kFileName.data(), kFileName.size(), kDirName.data(),
        kDirName.size());
    api.LLVMDIBuilderCreateCompileUnit(
        di.handle, LLVMDWARFSourceLanguageC11, di_file, kProducer.data(),
        kProducer.size(), 0, "", 0, 0, "", 0, LLVMDWARFEmissionFull, 0, 0, 0,
        "", 0, "", 0);
    static constexpr std::string_view kI32Name = "i32";
    auto* di_i32 = api.LLVMDIBuilderCreateBasicType(
        di.handle, kI32Name.data(), kI32Name.size(), 32, 0x05, LLVMDIFlagZero);
    LLVMMetadataRef sig_types[] = {di_i32, di_i32};
    auto* di_sub = api.LLVMDIBuilderCreateSubroutineType(
        di.handle, di_file, sig_types, 2, LLVMDIFlagZero);

    LLVMTypeRef params[] = {i32};
    auto* fn_type = api.LLVMFunctionType(i32, params, 1, 0);
    auto* fn = api.LLVMAddFunction(module.handle, "__crux_warm", fn_type);
    auto* bb = api.LLVMAppendBasicBlockInContext(context.handle, fn, "entry");
    const OwnedLlvm builder(api.LLVMCreateBuilderInContext(context.handle),
                            api.LLVMDisposeBuilder);
    api.LLVMPositionBuilderAtEnd(builder.handle, bb);

    static constexpr std::string_view kFnName = "__crux_warm";
    auto* sp = api.LLVMDIBuilderCreateFunction(
        di.handle, di_file, kFnName.data(), kFnName.size(), kFnName.data(),
        kFnName.size(), di_file, 1, di_sub, 1, 1, 1, LLVMDIFlagPrototyped, 0);
    api.LLVMSetSubprogram(fn, sp);
    auto* loc1 =
        api.LLVMDIBuilderCreateDebugLocation(context.handle, 1, 1, sp, nullptr);
    auto* loc2 =
        api.LLVMDIBuilderCreateDebugLocation(context.handle, 2, 1, sp, nullptr);
    api.LLVMSetCurrentDebugLocation2(builder.handle, loc1);

    auto* arg = api.LLVMGetParam(fn, 0);
    auto* slot = api.LLVMBuildAlloca(builder.handle, i32, "x");
    api.LLVMBuildStore(builder.handle, arg, slot);
    static constexpr std::string_view kVarName = "x";
    auto* var = api.LLVMDIBuilderCreateAutoVariable(
        di.handle, sp, kVarName.data(), kVarName.size(), di_file, 1, di_i32, 1,
        LLVMDIFlagZero, 0);
    auto* expr = api.LLVMDIBuilderCreateExpression(di.handle, nullptr, 0);
    api.LLVMDIBuilderInsertDeclareRecordAtEnd(di.handle, slot, var, expr, loc1,
                                              bb);

    api.LLVMSetCurrentDebugLocation2(builder.handle, loc2);
    auto* next = api.LLVMBuildBinOp(builder.handle, LLVMAdd, arg,
                                    api.LLVMConstInt(i32, 1, 0), "b");
    api.LLVMBuildStore(builder.handle, next, slot);
    api.LLVMBuildRet(builder.handle, next);
    api.LLVMDIBuilderFinalize(di.handle);

    (void)EmitObject(module.handle,
                     {options.triple, true, true, false, false, false, false,
                      options.cpu, options.features, options.opt_level},
                     pool);
  });
}

}  // namespace Agni
