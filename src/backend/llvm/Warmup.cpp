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

namespace Agni
{

void WarmLlvmParallelEmit(const EmitOptions& options, LlvmPoolPolicy pool)
{
    if (options.m_Triple.find("windows") != std::string::npos)
    {
        return;
    }
    static std::once_flag s_Once;
    std::call_once(
        k_Once,
        [&]
        {
            const auto k_ApiRes = TryGetLlvmApi();
            if (!k_ApiRes)
            {
                return;
            }
            const LlvmApi& api = **k_ApiRes;
            if (!InitializeLlvmTarget(options.m_Triple))
            {
                return;
            }
            const OwnedLlvm k_Context(api.m_LlvmContextCreate(), api.m_LlvmContextDispose);
            const OwnedLlvm k_Module(api.m_LlvmModuleCreateWithNameInContext("__crux_warm", k_Context.m_Handle),
                                     api.m_LlvmDisposeModule);
            auto* i32 = api.m_LlvmInt32TypeInContext(k_Context.m_Handle);
            const auto k_AddFlag = [&](const char* key, unsigned long long value)
            {
                api.m_LlvmAddModuleFlag(k_Module.m_Handle, LLVMModuleFlagBehaviorWarning, key, std::strlen(key),
                                        api.m_LlvmValueAsMetadata(api.m_LlvmConstInt(i32, value, 0)));
            };
            k_AddFlag("Dwarf Version", 5);
            k_AddFlag("Debug Info Version", api.m_LlvmDebugMetadataVersion());

            const OwnedLlvm k_Di(api.m_LlvmCreateDiBuilder(k_Module.m_Handle), api.m_LlvmDisposeDiBuilder);
            static constexpr std::string_view k_FileName = "warm.agni";
            static constexpr std::string_view k_DirName = ".";
            static constexpr std::string_view k_Producer = k_ToolName;
            auto* diFile = api.m_LlvmdiBuilderCreateFile(k_Di.m_Handle, k_FileName.data(), k_FileName.size(),
                                                         k_DirName.data(), k_DirName.size());
            api.m_LlvmdiBuilderCreateCompileUnit(k_Di.m_Handle, LLVMDWARFSourceLanguageC11, diFile, k_Producer.data(),
                                                 k_Producer.size(), 0, "", 0, 0, "", 0, LLVMDWARFEmissionFull, 0, 0, 0,
                                                 "", 0, "", 0);
            static constexpr std::string_view k_I32Name = "i32";
            auto* diI32 = api.m_LlvmdiBuilderCreateBasicType(k_Di.m_Handle, k_I32Name.data(), k_I32Name.size(), 32,
                                                             0x05, LLVMDIFlagZero);
            LLVMMetadataRef sigTypes[] = {diI32, diI32};
            auto* diSub = api.m_LlvmdiBuilderCreateSubroutineType(k_Di.m_Handle, diFile, sigTypes, 2, LLVMDIFlagZero);

            LLVMTypeRef params[] = {i32};
            auto* fnType = api.m_LlvmFunctionType(i32, params, 1, 0);
            auto* fn = api.m_LlvmAddFunction(k_Module.m_Handle, "__crux_warm", fnType);
            auto* bb = api.m_LlvmAppendBasicBlockInContext(k_Context.m_Handle, fn, "entry");
            const OwnedLlvm k_Builder(api.m_LlvmCreateBuilderInContext(k_Context.m_Handle), api.m_LlvmDisposeBuilder);
            api.m_LlvmPositionBuilderAtEnd(k_Builder.m_Handle, bb);

            static constexpr std::string_view k_FnName = "__crux_warm";
            auto* sp = api.m_LlvmdiBuilderCreateFunction(k_Di.m_Handle, diFile, k_FnName.data(), k_FnName.size(),
                                                         k_FnName.data(), k_FnName.size(), diFile, 1, diSub, 1, 1, 1,
                                                         LLVMDIFlagPrototyped, 0);
            api.m_LlvmSetSubprogram(fn, sp);
            auto* loc1 = api.m_LlvmdiBuilderCreateDebugLocation(k_Context.m_Handle, 1, 1, sp, nullptr);
            auto* loc2 = api.m_LlvmdiBuilderCreateDebugLocation(k_Context.m_Handle, 2, 1, sp, nullptr);
            api.m_LlvmSetCurrentDebugLocation2(k_Builder.m_Handle, loc1);

            auto* arg = api.m_LlvmGetParam(fn, 0);
            auto* slot = api.m_LlvmBuildAlloca(k_Builder.m_Handle, i32, "x");
            api.m_LlvmBuildStore(k_Builder.m_Handle, arg, slot);
            static constexpr std::string_view k_VarName = "x";
            auto* var = api.m_LlvmdiBuilderCreateAutoVariable(k_Di.m_Handle, sp, k_VarName.data(), k_VarName.size(),
                                                              diFile, 1, diI32, 1, LLVMDIFlagZero, 0);
            auto* expr = api.m_LlvmdiBuilderCreateExpression(k_Di.m_Handle, nullptr, 0);
            api.m_LlvmdiBuilderInsertDeclareRecordAtEnd(k_Di.m_Handle, slot, var, expr, loc1, bb);

            api.m_LlvmSetCurrentDebugLocation2(k_Builder.m_Handle, loc2);
            auto* next = api.m_LlvmBuildBinOp(k_Builder.m_Handle, LLVMAdd, arg, api.m_LlvmConstInt(i32, 1, 0), "b");
            api.m_LlvmBuildStore(k_Builder.m_Handle, next, slot);
            api.m_LlvmBuildRet(k_Builder.m_Handle, next);
            api.m_LlvmdiBuilderFinalize(k_Di.m_Handle);

            (void)EmitObject(k_Module.m_Handle,
                             {options.m_Triple, true, true, false, false, false, false, options.m_Cpu,
                              options.m_Features, options.m_OptLevel},
                             pool);
        });
}

} // namespace Agni
