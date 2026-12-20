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

namespace Agni {

namespace {
struct HostCpuInfo {
  std::string name;
  std::string features;
};
const HostCpuInfo& GetHostCpuInfo() {
  static const HostCpuInfo kInfo = [] {
    HostCpuInfo info;
    ReadLlvmHostCpu(info.name, info.features);
    return info;
  }();
  return kInfo;
}
void InitializeLlvmTimePasses(const LlvmApi& api) {
  const auto time_passes = TryEnvironmentValue("AGNI_INTERNAL_LLVM_TIME_PASSES");
  if (!time_passes || *time_passes != "1") {
    return;
  }
  static std::once_flag once;
  std::call_once(once, [&api] {
    static const char* const kArguments[] = {k_ToolName.data(), "-time-passes"};
    api.LLVMParseCommandLineOptions(static_cast<int>(std::size(kArguments)),
                                    kArguments, nullptr);
  });
}
void InitializeCoffAsanOptions(const LlvmApi& api) {
  static std::once_flag once;
  std::call_once(once, [&api] {
    // COFF has no weak non-COMDAT symbols for ASan's `__odr_asan_gen_*`
    // indicators, so multi-CGU `linkonce_odr` COMDAT vtables (`crux_vt$*`)
    // would fail linking with duplicate ODR indicator symbols unless ODR
    // indicators are disabled for COFF ASan builds.
    static const char* const kArguments[] = {k_ToolName.data(),
                                             "-asan-use-odr-indicator=0"};
    api.LLVMParseCommandLineOptions(static_cast<int>(std::size(kArguments)),
                                    kArguments, nullptr);
  });
}
}  // namespace
EmitResult EmitObject(LLVMModuleRef module, const EmitOptions& options,
                      LlvmPoolPolicy pool) {
  EmitResult result;
  const auto api_res = TryGetLlvmApi();
  if (!api_res) {
    result.error = api_res.error();
    return result;
  }
  const LlvmApi& api = **api_res;
  if (!InitializeLlvmTarget(options.triple)) {
    result.error = "no LLVM target for " + options.triple;
    return result;
  }
  LLVMTargetRef target = nullptr;
  char* message = nullptr;
  if (api.LLVMGetTargetFromTriple(options.triple.c_str(), &target, &message)) {
    result.error = TakeLlvmMessage(api, message);
    return result;
  }
  // The cc1 codegen flags of `clang -target <triple> -O0|-O2 -x ir -c`:
  // -target-cpu x86-64, no feature list (H5.2: the configured CPU / features),
  // -mrelocation-model pic (Windows and Linux; Linux links PIE). cc1's
  // -faddrsig has no C API setter: no .llvm_addrsig section (p1b plan Calls
  // D25).
  std::string resolved_cpu;
  std::string resolved_features;
  if (options.cpu == "native") {
    const auto& host = GetHostCpuInfo();
    resolved_cpu = host.name;
    resolved_features = host.features;
    if (!options.features.empty()) {
      if (!resolved_features.empty()) {
        resolved_features += ',';
      }
      resolved_features += options.features;
    }
  }
  const OptRecipe recipe = SelectOptRecipe(options);
  if (recipe.pipeline.empty()) {
    result.error = "AGNI_INTERNAL_O1_PIPELINE: malformed recipe";
    return result;
  }
  const std::string_view cpu_eff = options.cpu == "native"
                                       ? std::string_view(resolved_cpu)
                                       : std::string_view(options.cpu);
  const std::string_view feat_eff = options.cpu == "native"
                                        ? std::string_view(resolved_features)
                                        : std::string_view(options.features);
  std::string tm_key;
  tm_key.reserve(options.triple.size() + cpu_eff.size() + feat_eff.size() + 32);
  tm_key += options.triple;
  tm_key.push_back('\0');
  tm_key += cpu_eff;
  tm_key.push_back('\0');
  tm_key += feat_eff;
  tm_key.push_back('\0');
  tm_key += std::to_string(static_cast<int>(recipe.codegen));
  tm_key.push_back(options.pic ? 'P' : 'S');
  // Code model is currently LLVMCodeModelDefault everywhere.
  tm_key.push_back('D');
  llvm_internal::MachineLease machine(api, tm_key, pool);
  if (!machine.pm.tm) {
    const OwnedLlvm machine_options(api.LLVMCreateTargetMachineOptions(),
                                    api.LLVMDisposeTargetMachineOptions);
    api.LLVMTargetMachineOptionsSetCPU(
        machine_options.handle,
        options.cpu == "native" ? resolved_cpu.c_str() : options.cpu.c_str());
    api.LLVMTargetMachineOptionsSetFeatures(machine_options.handle,
                                            options.cpu == "native"
                                                ? resolved_features.c_str()
                                                : options.features.c_str());
    api.LLVMTargetMachineOptionsSetCodeGenOptLevel(machine_options.handle,
                                                   recipe.codegen);
    api.LLVMTargetMachineOptionsSetRelocMode(
        machine_options.handle, options.pic ? LLVMRelocPIC : LLVMRelocStatic);
    machine.pm.tm = api.LLVMCreateTargetMachineWithOptions(
        target, options.triple.c_str(), machine_options.handle);
    if (!machine.pm.tm) {
      result.error =
          "cannot create an LLVM target machine for " + options.triple;
      return result;
    }
    machine.pm.data_layout = api.LLVMCreateTargetDataLayout(machine.pm.tm);
  }
  api.LLVMSetTarget(module, options.triple.c_str());
  api.LLVMSetModuleDataLayout(module, machine.pm.data_layout);
  // PipelineTuningOptions per recipe (clang's O2: loop + SLP vectorization,
  // interleaving, unrolling), pooled per worker across CGUs.
  llvm_internal::PassOptionsLease pass_options(api, recipe, pool.resident);
  // H1.5 (D81): sanitizer passes after default<Ox> (clang's OptimizerLast
  // slot), sancov first.
  std::string pipeline = recipe.pipeline;
  if (options.fuzzer_coverage) {
    pipeline += ",sancov-module";
  }
  if (options.address_sanitizer) {
    if (ObjectFormatForTriple(options.triple) == ObjectFormat::Coff) {
      InitializeCoffAsanOptions(api);
    }
    pipeline += ",asan";
  }
  if (options.thread_sanitizer) {
    // R8.2: the module pass adds the `tsan.module_ctor`; the function pass
    // instruments accesses + atomics of functions carrying `sanitize_thread`.
    pipeline += ",tsan-module,function(tsan)";
  }
  InitializeLlvmTimePasses(api);
  const auto passes_start = std::chrono::steady_clock::now();
  if (LLVMErrorRef error = api.LLVMRunPasses(
          module, pipeline.c_str(), machine.pm.tm, pass_options.handle)) {
    result.error = TakePassError(api, error, "LLVM pass pipeline failed");
    return result;
  }
  result.llvm_passes_ms = std::chrono::duration<double, std::milli>(
                              std::chrono::steady_clock::now() - passes_start)
                              .count();
  const bool emit_bitcode = options.thin_lto && options.optimize;
  if (!emit_bitcode) {
    if ((options.fuzzer_coverage || options.address_sanitizer ||
         options.thread_sanitizer) &&
        options.triple.find("linux") != std::string::npos) {
      llvm_internal::CtorsToInitArray(api, module);
    }
    llvm_internal::FunctionSections(api, module,
                                    ObjectFormatForTriple(options.triple));
  }
  if (options.verify_after_passes) {
    char* verify_message = nullptr;
    const bool broken =
        api.LLVMVerifyModule(module, LLVMReturnStatusAction, &verify_message);
    auto text = TakeLlvmMessage(api, verify_message);
    if (broken) {
      result.error = "LLVM verifier after passes: " + text;
      return result;
    }
  }
  const auto mc_start = std::chrono::steady_clock::now();
  LLVMMemoryBufferRef buffer = nullptr;
  if (emit_bitcode) {
    buffer = api.LLVMWriteBitcodeToMemoryBuffer(module);
    if (!buffer) {
      result.error = "LLVMWriteBitcodeToMemoryBuffer failed";
      return result;
    }
  } else if (api.LLVMTargetMachineEmitToMemoryBuffer(
                 machine.pm.tm, module, LLVMObjectFile, &message, &buffer)) {
    result.error = TakeLlvmMessage(api, message);
    return result;
  }
  result.llvm_mc_emit_ms = std::chrono::duration<double, std::milli>(
                               std::chrono::steady_clock::now() - mc_start)
                               .count();
  const OwnedLlvm object(buffer, api.LLVMDisposeMemoryBuffer);
  result.object.assign(api.LLVMGetBufferStart(object.handle),
                       api.LLVMGetBufferSize(object.handle));
  machine.reusable = true;
  return result;
}
LlvmFatalScope::LlvmFatalScope(const LlvmApi& llvm) : api_(llvm) {
  api_.LLVMInstallFatalErrorHandler(CrashFatalError);
}
LlvmFatalScope::~LlvmFatalScope() { api_.LLVMResetFatalErrorHandler(); }

}  // namespace Agni
