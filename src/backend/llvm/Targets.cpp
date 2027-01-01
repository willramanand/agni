#include "backend/llvm/Targets.hpp"

#include <array>
#include <iterator>
#include <map>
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
struct TripleDefaults
{
    std::string_view m_Triple;
    std::string_view m_DefaultCpu;
    std::string_view m_Datalayout;
};

constexpr std::array<TripleDefaults, 8> k_KnownTriples = {{
    {"x86_64-pc-windows-msvc", "x86-64",
     "e-m:w-p270:32:32-p271:32:32-p272:64:64-i64:64-i128:128-f80:128-n8:16:32:64-S128"},
    {"x86_64-unknown-linux-gnu", "x86-64",
     "e-m:e-p270:32:32-p271:32:32-p272:64:64-i64:64-i128:128-f80:128-n8:16:32:64-S128"},
    {"arm64-apple-darwin", "apple-m1", "e-m:o-p270:32:32-p271:32:32-p272:64:64-i64:64-i128:128-n32:64-S128-Fn32"},
    {"aarch64-pc-windows-msvc", "generic",
     "e-m:w-p270:32:32-p271:32:32-p272:64:64-p:64:64-i32:32-i64:64-i128:128-n32:64-S128-Fn32"},
    {"aarch64-unknown-linux-gnu", "generic",
     "e-m:e-p270:32:32-p271:32:32-p272:64:64-i8:8:32-i16:16:32-i64:64-i128:128-n32:64-S128-Fn32"},
    {"x86_64-apple-darwin", "x86-64",
     "e-m:o-p270:32:32-p271:32:32-p272:64:64-i64:64-i128:128-f80:128-n8:16:32:64-S128"},
    {"aarch64-linux-android", "generic",
     "e-m:e-p270:32:32-p271:32:32-p272:64:64-i8:8:32-i16:16:32-i64:64-i128:128-n32:64-S128-Fn32"},
    {"x86_64-linux-android", "x86-64",
     "e-m:e-p270:32:32-p271:32:32-p272:64:64-i64:64-i128:128-f80:128-n8:16:32:64-S128"},
}};

auto TripleArch(std::string_view triple) noexcept -> std::string_view
{
    return triple.substr(0, triple.find('-'));
}

auto FindKnownTriple(std::string_view triple) noexcept -> const TripleDefaults*
{
    for (const auto& entry : k_KnownTriples)
    {
        if (entry.m_Triple == triple)
        {
            return &entry;
        }
    }
    if (triple.starts_with("aarch64-apple-darwin"))
    {
        return &k_KnownTriples[2];
    }
    if (triple.starts_with("arm64-apple-darwin"))
    {
        return &k_KnownTriples[2];
    }
    if (triple.starts_with("arm64-unknown-linux-gnu"))
    {
        return &k_KnownTriples[4];
    }
    if (triple.starts_with("aarch64-linux-android") || triple.starts_with("arm64-linux-android"))
    {
        return &k_KnownTriples[6];
    }
    if (triple.starts_with("x86_64-linux-android"))
    {
        return &k_KnownTriples[7];
    }
    return nullptr;
}

auto IsAbiSignificantSpec(std::string_view token) noexcept -> bool
{
    if (token.empty())
    {
        return false;
    }
    const char k_Kind = token.front();
    // Endianness, mangling, pointer layout, integer/float/vector/aggregate/stack alignment.
    // Non-ABI hints such as native integer widths ('n') or function pointer alignment ('F')
    // are intentionally excluded from hard ABI failure checks.
    return k_Kind == 'e' || k_Kind == 'E' || k_Kind == 'm' || k_Kind == 'p' || k_Kind == 'i' || k_Kind == 'f' ||
           k_Kind == 'v' || k_Kind == 'a' || k_Kind == 'S';
}

auto ExtractAbiSpecs(std::string_view layout) -> std::map<std::string, std::string, std::less<>>
{
    std::map<std::string, std::string, std::less<>> specs;
    size_t pos = 0;
    while (pos < layout.size())
    {
        const size_t k_End = layout.find('-', pos);
        const std::string_view k_Token =
            k_End == std::string_view::npos ? layout.substr(pos) : layout.substr(pos, k_End - pos);
        if (IsAbiSignificantSpec(k_Token))
        {
            const size_t k_Colon = k_Token.find(':');
            std::string key;
            if (k_Token == "e" || k_Token == "E")
            {
                key = "endian";
            }
            else if (k_Token.starts_with("m:"))
            {
                key = "mangle";
            }
            else if (k_Token.starts_with('S'))
            {
                key = "stack";
            }
            else if (k_Colon != std::string_view::npos)
            {
                key = std::string(k_Token.substr(0, k_Colon));
            }
            else
            {
                key = std::string(k_Token);
            }
            specs[std::move(key)] = std::string(k_Token);
        }
        if (k_End == std::string_view::npos)
        {
            break;
        }
        pos = k_End + 1;
    }
    return specs;
}

// One LLVM target per architecture, each registered once per process (H7.0b:
// X86, AArch64, RISCV; the arch component of `arch-vendor-os` picks it). Any
// other triple has no target.
auto InitializeTarget(const LlvmApi& api, std::string_view triple) -> bool
{
    const std::string_view k_Arch = TripleArch(triple);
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

auto IsAArch64Triple(std::string_view triple) noexcept -> bool
{
    const std::string_view k_Arch = TripleArch(triple);
    return k_Arch == "aarch64" || k_Arch == "arm64";
}

auto IsHostTripleArch(std::string_view triple) noexcept -> bool
{
    const std::string_view k_Arch = TripleArch(triple);
#if defined(_M_X64) || defined(__x86_64__)
    return k_Arch == "x86_64";
#elif defined(_M_ARM64) || defined(__aarch64__)
    return k_Arch == "aarch64" || k_Arch == "arm64";
#elif defined(__riscv) && (__riscv_xlen == 64)
    return k_Arch == "riscv64";
#else
    (void)k_Arch;
    return false;
#endif
}

auto DefaultCpuForTriple(std::string_view triple) noexcept -> std::string_view
{
    if (const auto* known = FindKnownTriple(triple))
    {
        return known->m_DefaultCpu;
    }
    const std::string_view k_Arch = TripleArch(triple);
    if (k_Arch == "x86_64")
    {
        return "x86-64";
    }
    return "generic";
}

auto ExpectedDataLayoutForTriple(std::string_view triple) noexcept -> std::string_view
{
    if (const auto* known = FindKnownTriple(triple))
    {
        return known->m_Datalayout;
    }
    return {};
}

auto VerifyTargetDataLayout(std::string_view triple, std::string_view actualLayout, std::string_view expectedLayout)
    -> std::string
{
    if (expectedLayout.empty())
    {
        return {};
    }
    if (actualLayout.empty())
    {
        return "LLVM returned empty data layout for " + std::string(triple);
    }
    if (actualLayout == expectedLayout)
    {
        return {};
    }
    const auto k_Actual = ExtractAbiSpecs(actualLayout);
    const auto k_Expected = ExtractAbiSpecs(expectedLayout);
    for (const auto& [k_Key, k_Val] : k_Expected)
    {
        const auto k_It = k_Actual.find(k_Key);
        if (k_It == k_Actual.end())
        {
            return "target data layout mismatch for " + std::string(triple) + ": missing ABI spec '" + k_Val +
                   "' (actual='" + std::string(actualLayout) + "', expected='" + std::string(expectedLayout) + "')";
        }
        if (k_It->second != k_Val)
        {
            return "target data layout mismatch for " + std::string(triple) + ": '" + k_It->second + "' != '" + k_Val +
                   "' (actual='" + std::string(actualLayout) + "', expected='" + std::string(expectedLayout) + "')";
        }
    }
    for (const auto& [k_Key, k_Val] : k_Actual)
    {
        if (!k_Expected.contains(k_Key))
        {
            // Extra integer/float/vector/pointer alignment specs introduced by LLVM/Clang
            // can change aggregate padding and calling convention layout.
            return "target data layout mismatch for " + std::string(triple) + ": unexpected ABI spec '" + k_Val +
                   "' (actual='" + std::string(actualLayout) + "', expected='" + std::string(expectedLayout) + "')";
        }
    }
    return {};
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
