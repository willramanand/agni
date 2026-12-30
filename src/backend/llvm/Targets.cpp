#include "backend/llvm/Targets.hpp"

#include <iterator>
#include <mutex>
#include <string>
#include <string_view>

#include "backend/llvm/LlvmApi.hpp"
#include "backend/llvm/Ownership.hpp"
#include "support/ToolName.hpp"

namespace Agni
{

namespace
{
// One LLVM target per architecture, each registered once per process (H7.0b:
// X86, AArch64, RISCV; the arch component of `arch-vendor-os` picks it). Any
// other triple has no target.
auto InitializeTarget(const LlvmApi& api, std::string_view triple) -> bool
{
    const std::string_view k_Arch = triple.substr(0, triple.find('-'));
    if (k_Arch == "x86_64")
    {
        static const bool k_X86 = [&api]
        {
            api.m_LlvmInitializeX86TargetInfo();
            api.m_LlvmInitializeX86Target();
            api.m_LlvmInitializeX86TargetMc();
            api.m_LlvmInitializeX86AsmPrinter();
            api.m_LlvmInitializeX86AsmParser();
            return true;
        }();
        return k_X86;
    }
    if (k_Arch == "aarch64" || k_Arch == "arm64")
    {
        static const bool k_Aarch64 = [&api]
        {
            api.m_LlvmInitializeAArch64TargetInfo();
            api.m_LlvmInitializeAArch64Target();
            api.m_LlvmInitializeAArch64TargetMc();
            api.m_LlvmInitializeAArch64AsmPrinter();
            api.m_LlvmInitializeAArch64AsmParser();
            return true;
        }();
        return k_Aarch64;
    }
    if (k_Arch == "riscv64" || k_Arch == "riscv32")
    {
        static const bool k_Riscv = [&api]
        {
            api.m_LlvmInitializeRiscvTargetInfo();
            api.m_LlvmInitializeRiscvTarget();
            api.m_LlvmInitializeRiscvTargetMc();
            api.m_LlvmInitializeRiscvAsmPrinter();
            api.m_LlvmInitializeRiscvAsmParser();
            return true;
        }();
        return k_Riscv;
    }
    return false;
}
} // namespace
void ReadLlvmHostCpu(std::string& name, std::string& features)
{
    const auto k_ApiRes = TryGetLlvmApi();
    if (!k_ApiRes)
    {
        return;
    }
    const auto& api = **k_ApiRes;
    if (char* value = api.m_LlvmGetHostCpuName())
    {
        name = TakeLlvmMessage(api, value);
    }
    if (char* value = api.m_LlvmGetHostCpuFeatures())
    {
        features = TakeLlvmMessage(api, value);
    }
}

auto InitializeLlvmTarget(std::string_view triple) -> bool
{
    const auto k_ApiRes = TryGetLlvmApi();
    if (!k_ApiRes)
    {
        return false;
    }
    return InitializeTarget(**k_ApiRes, triple);
}
void InitializeFuzzerCoverage()
{
    static std::once_flag once;
    std::call_once(once,
                   []
                   {
                       const auto k_ApiRes = TryGetLlvmApi();
                       if (!k_ApiRes)
                       {
                           return;
                       }
                       // clang -fsanitize=fuzzer: edge coverage, inline 8-bit counters, PC table,
                       // trace-cmp (SanitizerCoverage.cpp cl::opts; history.md#debug-sanitizers
                       // audit "Sanitizer runtimes").
                       static const char* const k_Arguments[] = {
                           k_ToolName.data(), "-sanitizer-coverage-level=3", "-sanitizer-coverage-inline-8bit-counters",
                           "-sanitizer-coverage-pc-table", "-sanitizer-coverage-trace-compares"};
                       (*k_ApiRes)->m_LlvmParseCommandLineOptions(static_cast<int>(std::size(k_Arguments)), k_Arguments,
                                                                  nullptr);
                   });
}

} // namespace Agni
