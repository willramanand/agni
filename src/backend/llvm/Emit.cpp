#include "backend/llvm/Emit.hpp"

#include <llvm-c/Analysis.h>
#include <llvm-c/Error.h>
#include <llvm-c/TargetMachine.h>
#include <llvm-c/Types.h>

#include <chrono>
#include <iterator>
#include <mutex>
#include <ratio>
#include <string>
#include <string_view>

#include "backend/llvm/LlvmApi.hpp"
#include "backend/llvm/ModuleSections.hpp"
#include "backend/llvm/Optimization.hpp"
#include "backend/llvm/Ownership.hpp"
#include "backend/llvm/TargetPool.hpp"
#include "backend/llvm/Targets.hpp"
#include "platform/Crash.hpp"
#include "platform/Environment.hpp"
#include "support/ToolName.hpp"
#include "target/ObjectFormat.hpp"

namespace Agni
{

namespace
{
struct HostCpuInfo
{
    std::string m_Name;
    std::string m_Features;
};
auto GetHostCpuInfo() -> const HostCpuInfo&
{
    static const HostCpuInfo k_Info = []
    {
        HostCpuInfo info;
        ReadLlvmHostCpu(info.m_Name, info.m_Features);
        return info;
    }();
    return k_Info;
}
void InitializeLlvmTimePasses(const LlvmApi& api)
{
    const auto k_TimePasses = TryEnvironmentValue("AGNI_INTERNAL_LLVM_TIME_PASSES");
    if (!k_TimePasses || *k_TimePasses != "1")
    {
        return;
    }
    static std::once_flag once;
    std::call_once(once,
                   [&api]
                   {
                       static const char* const k_Arguments[] = {k_ToolName.data(), "-time-passes"};
                       api.m_LlvmParseCommandLineOptions(static_cast<int>(std::size(k_Arguments)), k_Arguments,
                                                         nullptr);
                   });
}
void InitializeCoffAsanOptions(const LlvmApi& api)
{
    static std::once_flag once;
    std::call_once(once,
                   [&api]
                   {
                       // COFF has no weak non-COMDAT symbols for ASan's `__odr_asan_gen_*`
                       // indicators, so multi-CGU `linkonce_odr` COMDAT vtables (`agni_vt$*`)
                       // would fail linking with duplicate ODR indicator symbols unless ODR
                       // indicators are disabled for COFF ASan builds.
                       static const char* const k_Arguments[] = {k_ToolName.data(), "-asan-use-odr-indicator=0"};
                       api.m_LlvmParseCommandLineOptions(static_cast<int>(std::size(k_Arguments)), k_Arguments,
                                                         nullptr);
                   });
}
} // namespace
auto EmitObject(LLVMModuleRef module, const EmitOptions& options, LlvmPoolPolicy pool) -> EmitResult
{
    EmitResult result;
    const auto k_ApiRes = TryGetLlvmApi();
    if (!k_ApiRes)
    {
        result.m_Error = k_ApiRes.error();
        return result;
    }
    const LlvmApi& api = **k_ApiRes;
    if (!InitializeLlvmTarget(options.m_Triple))
    {
        result.m_Error = "no LLVM target for " + options.m_Triple;
        return result;
    }
    LLVMTargetRef target = nullptr;
    char* message = nullptr;
    if (api.m_LlvmGetTargetFromTriple(options.m_Triple.c_str(), &target, &message))
    {
        result.m_Error = TakeLlvmMessage(api, message);
        return result;
    }
    // The cc1 codegen flags of `clang -target <triple> -O0|-O2 -x ir -c`:
    // -target-cpu x86-64, no feature list (H5.2: the configured CPU / features),
    // -mrelocation-model pic (Windows and Linux; Linux links PIE). cc1's
    // -faddrsig has no C API setter: no .llvm_addrsig section (p1b plan Calls
    // D25).
    std::string resolvedCpu;
    std::string resolvedFeatures;
    if (options.m_Cpu == "native")
    {
        const auto& host = GetHostCpuInfo();
        resolvedCpu = host.m_Name;
        resolvedFeatures = host.m_Features;
        if (!options.m_Features.empty())
        {
            if (!resolvedFeatures.empty())
            {
                resolvedFeatures += ',';
            }
            resolvedFeatures += options.m_Features;
        }
    }
    const OptRecipe k_Recipe = SelectOptRecipe(options);
    if (k_Recipe.m_Pipeline.empty())
    {
        result.m_Error = "AGNI_INTERNAL_O1_PIPELINE: malformed recipe";
        return result;
    }
    const std::string_view k_CpuEff =
        options.m_Cpu == "native" ? std::string_view(resolvedCpu) : std::string_view(options.m_Cpu);
    const std::string_view k_FeatEff =
        options.m_Cpu == "native" ? std::string_view(resolvedFeatures) : std::string_view(options.m_Features);
    std::string tmKey;
    tmKey.reserve(options.m_Triple.size() + k_CpuEff.size() + k_FeatEff.size() + 32);
    tmKey += options.m_Triple;
    tmKey.push_back('\0');
    tmKey += k_CpuEff;
    tmKey.push_back('\0');
    tmKey += k_FeatEff;
    tmKey.push_back('\0');
    tmKey += std::to_string(static_cast<int>(k_Recipe.m_Codegen));
    tmKey.push_back(options.m_Pic ? 'P' : 'S');
    // Code model is currently LLVMCodeModelDefault everywhere.
    tmKey.push_back('D');
    LlvmInternal::MachineLease machine(api, tmKey, pool);
    if (!machine.m_Pm.m_Tm)
    {
        const OwnedLlvm k_MachineOptions(api.m_LlvmCreateTargetMachineOptions(), api.m_LlvmDisposeTargetMachineOptions);
        api.m_LlvmTargetMachineOptionsSetCpu(k_MachineOptions.m_Handle,
                                             options.m_Cpu == "native" ? resolvedCpu.c_str() : options.m_Cpu.c_str());
        api.m_LlvmTargetMachineOptionsSetFeatures(k_MachineOptions.m_Handle, options.m_Cpu == "native"
                                                                                 ? resolvedFeatures.c_str()
                                                                                 : options.m_Features.c_str());
        api.m_LlvmTargetMachineOptionsSetCodeGenOptLevel(k_MachineOptions.m_Handle, k_Recipe.m_Codegen);
        api.m_LlvmTargetMachineOptionsSetRelocMode(k_MachineOptions.m_Handle,
                                                   options.m_Pic ? LLVMRelocPIC : LLVMRelocStatic);
        machine.m_Pm.m_Tm =
            api.m_LlvmCreateTargetMachineWithOptions(target, options.m_Triple.c_str(), k_MachineOptions.m_Handle);
        if (!machine.m_Pm.m_Tm)
        {
            result.m_Error = "cannot create an LLVM target machine for " + options.m_Triple;
            return result;
        }
        machine.m_Pm.m_DataLayout = api.m_LlvmCreateTargetDataLayout(machine.m_Pm.m_Tm);
    }
    api.m_LlvmSetTarget(module, options.m_Triple.c_str());
    api.m_LlvmSetModuleDataLayout(module, machine.m_Pm.m_DataLayout);
    // PipelineTuningOptions per recipe (clang's O2: loop + SLP vectorization,
    // interleaving, unrolling), pooled per worker across CGUs.
    const LlvmInternal::PassOptionsLease k_PassOptions(api, k_Recipe, pool.m_Resident);
    // H1.5 (D81): sanitizer passes after default<Ox> (clang's OptimizerLast
    // slot), sancov first.
    std::string pipeline = k_Recipe.m_Pipeline;
    if (options.m_FuzzerCoverage)
    {
        pipeline += ",sancov-module";
    }
    if (options.m_AddressSanitizer)
    {
        if (ObjectFormatForTriple(options.m_Triple) == ObjectFormat::Coff)
        {
            InitializeCoffAsanOptions(api);
        }
        pipeline += ",asan";
    }
    if (options.m_ThreadSanitizer)
    {
        // R8.2: the module pass adds the `tsan.module_ctor`; the function pass
        // instruments accesses + atomics of functions carrying `sanitize_thread`.
        pipeline += ",tsan-module,function(tsan)";
    }
    InitializeLlvmTimePasses(api);
    const auto k_PassesStart = std::chrono::steady_clock::now();
    if (LLVMErrorRef error = api.m_LlvmRunPasses(module, pipeline.c_str(), machine.m_Pm.m_Tm, k_PassOptions.m_Handle))
    {
        result.m_Error = TakePassError(api, error, "LLVM pass pipeline failed");
        return result;
    }
    result.m_LlvmPassesMs =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - k_PassesStart).count();
    const bool k_EmitBitcode = options.m_ThinLto && options.m_Optimize;
    if (!k_EmitBitcode)
    {
        if ((options.m_FuzzerCoverage || options.m_AddressSanitizer || options.m_ThreadSanitizer) &&
            options.m_Triple.find("linux") != std::string::npos)
        {
            LlvmInternal::CtorsToInitArray(api, module);
        }
        LlvmInternal::FunctionSections(api, module, ObjectFormatForTriple(options.m_Triple));
    }
    if (options.m_VerifyAfterPasses)
    {
        char* verifyMessage = nullptr;
        const bool k_Broken = api.m_LlvmVerifyModule(module, LLVMReturnStatusAction, &verifyMessage);
        const auto k_Text = TakeLlvmMessage(api, verifyMessage);
        if (k_Broken)
        {
            result.m_Error = "LLVM verifier after passes: " + k_Text;
            return result;
        }
    }
    const auto k_McStart = std::chrono::steady_clock::now();
    LLVMMemoryBufferRef buffer = nullptr;
    if (k_EmitBitcode)
    {
        buffer = api.m_LlvmWriteBitcodeToMemoryBuffer(module);
        if (!buffer)
        {
            result.m_Error = "LLVMWriteBitcodeToMemoryBuffer failed";
            return result;
        }
    }
    else if (api.m_LlvmTargetMachineEmitToMemoryBuffer(machine.m_Pm.m_Tm, module, LLVMObjectFile, &message, &buffer))
    {
        result.m_Error = TakeLlvmMessage(api, message);
        return result;
    }
    result.m_LlvmMcEmitMs =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - k_McStart).count();
    const OwnedLlvm k_Object(buffer, api.m_LlvmDisposeMemoryBuffer);
    result.m_Object.assign(api.m_LlvmGetBufferStart(k_Object.m_Handle), api.m_LlvmGetBufferSize(k_Object.m_Handle));
    machine.m_Reusable = true;
    return result;
}
LlvmFatalScope::LlvmFatalScope(const LlvmApi& llvm) : m_Api(llvm)
{
    m_Api.m_LlvmInstallFatalErrorHandler(CrashFatalError);
}
LlvmFatalScope::~LlvmFatalScope()
{
    m_Api.m_LlvmResetFatalErrorHandler();
}

} // namespace Agni
