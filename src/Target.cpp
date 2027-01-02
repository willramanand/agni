#include "Target.hpp"

#include "support/json_escape/JsonEscape.hpp"
#include "target/ObjectFormat.hpp"

#include <algorithm>
#include <array>
#include <iterator>
#include <optional>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Agni
{
auto ValidLinkLibrary(std::string_view name) -> bool
{
    // Untrusted (manifest / command line): a bare library name, never a flag (`-`, `/`),
    // a path (no separator in the charset) or a relative step (no leading `.`).
    if (name.empty() || name.size() > k_MaxLinkLibraryName || name.front() == '-' || name.front() == '.')
    {
        return false;
    }
    for (const char k_C : name)
    {
        const bool k_Ok = (k_C >= 'a' && k_C <= 'z') || (k_C >= 'A' && k_C <= 'Z') || (k_C >= '0' && k_C <= '9') ||
                          k_C == '_' || k_C == '.' || k_C == '+' || k_C == '-';
        if (!k_Ok)
        {
            return false;
        }
    }
    return true;
}
auto LinkLibraryArgument(const TargetDescription& target, std::string_view name) -> std::string
{
    return TargetLinkFlavor(target) == LinkFlavor::CoffMsvc ? std::string(name) + ".lib" : "-l" + std::string(name);
}
auto LinkLibrariesKey(const std::vector<std::string>& names) -> std::string
{
    std::string key;
    for (const auto& name : names)
    {
        key += (key.empty() ? "libs=" : ",") + name;
    }
    return key;
}
namespace
{
constexpr std::array k_Targets = {
    TargetDescription{"windows-x64", "windows", "x86_64", "msvc", "msvc", "x86_64-pc-windows-msvc", 64,
                      "e-m:w-p270:32:32-p271:32:32-p272:64:64-i64:64-i128:128-f80:128-n8:16:32:64-S128"},
    TargetDescription{"linux-x64", "linux", "x86_64", "sysv", "gnu", "x86_64-unknown-linux-gnu", 64,
                      "e-m:e-p270:32:32-p271:32:32-p272:64:64-i64:64-i128:128-f80:128-n8:16:32:64-S128"},
    TargetDescription{"macos-arm64", "macos", "aarch64", "darwin", "darwin", "arm64-apple-darwin", 64,
                      "e-m:o-p270:32:32-p271:32:32-p272:64:64-i64:64-i128:128-n32:64-S128-Fn32"},
    TargetDescription{"windows-arm64", "windows", "aarch64", "msvc", "msvc", "aarch64-pc-windows-msvc", 64,
                      "e-m:w-p270:32:32-p271:32:32-p272:64:64-p:64:64-i32:32-i64:64-i128:128-n32:64-S128-Fn32"},
    TargetDescription{"linux-arm64", "linux", "aarch64", "aapcs64", "gnu", "aarch64-unknown-linux-gnu", 64,
                      "e-m:e-p270:32:32-p271:32:32-p272:64:64-i8:8:32-i16:16:32-i64:64-i128:128-"
                      "n32:64-S128-Fn32"},
    TargetDescription{"macos-x64", "macos", "x86_64", "darwin", "darwin", "x86_64-apple-darwin", 64,
                      "e-m:o-p270:32:32-p271:32:32-p272:64:64-i64:64-i128:128-f80:128-n8:16:32:64-S128"},
    TargetDescription{"windows-x64-gnu", "windows", "x86_64", "gnu", "ucrt", "x86_64-w64-windows-gnu", 64,
                      "e-m:w-p270:32:32-p271:32:32-p272:64:64-i64:64-i128:128-f80:128-n8:16:32:64-S128"}};
} // namespace
auto CScalarType(const TargetDescription& target, std::string_view name) -> const char*
{
    if (!name.starts_with("c_"))
    {
        return nullptr;
    }
    const std::string_view k_Os = target.m_Os;
    const std::string_view k_Arch = target.m_Arch;
    // Windows is LLP64 (32-bit long); Linux / macOS LP64. Plain char is unsigned on AArch64
    // Linux (AAPCS64), signed on Apple and Windows AArch64 and on every x86_64 target.
    const bool k_Long32 = k_Os == "windows";
    const bool k_CharUnsigned = k_Arch == "aarch64" && k_Os == "linux";
    struct Row
    {
        std::string_view m_C;
        const char* m_Agni;
    };
    static constexpr Row k_Fixed[] = {{"c_schar", "i8"},      {"c_uchar", "u8"},      {"c_short", "i16"},
                                      {"c_ushort", "u16"},    {"c_int", "i32"},       {"c_uint", "u32"},
                                      {"c_longlong", "i64"},  {"c_ulonglong", "u64"}, {"c_size", "usize"},
                                      {"c_ptrdiff", "isize"}, {"c_bool", "bool"}};
    if (name == "c_char")
    {
        return k_CharUnsigned ? "u8" : "i8";
    }
    if (name == "c_long")
    {
        return k_Long32 ? "i32" : "i64";
    }
    if (name == "c_ulong")
    {
        return k_Long32 ? "u32" : "u64";
    }
    for (const auto& row : k_Fixed)
    {
        if (row.m_C == name)
        {
            return row.m_Agni;
        }
    }
    return nullptr;
}
auto CExtendsSmallIntegers(const TargetDescription& target) -> bool
{
    // x86_64 SysV / Apple callers extend, Win64 does not; AAPCS64 and Windows ARM64 never do, only
    // Apple's DarwinPCS does (clang: `signext` / `zeroext` appear exactly there).
    const std::string_view k_Os = target.m_Os;
    const std::string_view k_Arch = target.m_Arch;
    return (k_Arch == "x86_64" && k_Os != "windows") || (k_Arch == "aarch64" && k_Os == "macos");
}
auto CBoolZeroext(const TargetDescription& target) -> bool
{
    // `_Bool` is `zeroext i1` on every x86_64 target (Win64 included) and Apple arm64; AAPCS64 and
    // Windows ARM64 take the plain `i1`.
    const std::string_view k_Os = target.m_Os;
    const std::string_view k_Arch = target.m_Arch;
    return k_Arch == "x86_64" || (k_Arch == "aarch64" && k_Os == "macos");
}
auto ResolveCAggregateRule(const TargetDescription& target) -> CAggregateRule
{
    const std::string_view k_Os = target.m_Os;
    const std::string_view k_Arch = target.m_Arch;
    if (k_Arch == "aarch64")
    {
        return CAggregateRule::Aapcs64;
    }
    if (k_Arch != "x86_64")
    {
        return CAggregateRule::Unsupported;
    }
    return k_Os == "windows" ? CAggregateRule::Win64 : CAggregateRule::SysV;
}
auto AbiUnsupported(const TargetDescription& target, Agni::Abi abi) -> const char*
{
    const std::string_view k_Os = target.m_Os;
    const std::string_view k_Arch = target.m_Arch;
    switch (abi)
    {
    case Agni::Abi::C:
        return nullptr;
    case Agni::Abi::SysV64:
    case Agni::Abi::Win64:
        return k_Arch == "x86_64" ? nullptr : "it is an x86-64 convention";
    case Agni::Abi::EfiApi:
        return k_Arch == "x86_64" || k_Arch == "aarch64" ? nullptr : "UEFI has no convention on this architecture";
    case Agni::Abi::VectorCall:
        return k_Arch == "x86_64" && k_Os == "windows" ? nullptr : "it is a Windows x64 convention";
    }
    return nullptr;
}
namespace
{
// The x86_64 convention `abi` stands for (efiapi = win64, C = the target's own); aarch64 has
// only C (efiapi = AAPCS64), so it maps there unchanged.
auto X86Convention(const TargetDescription& target, Agni::Abi abi) -> Agni::Abi
{
    if (abi == Agni::Abi::EfiApi)
    {
        return std::string_view(target.m_Arch) == "x86_64" ? Agni::Abi::Win64 : Agni::Abi::C;
    }
    if (abi == Agni::Abi::C && std::string_view(target.m_Arch) == "x86_64")
    {
        return std::string_view(target.m_Os) == "windows" ? Agni::Abi::Win64 : Agni::Abi::SysV64;
    }
    return abi;
}
} // namespace
auto ResolveCAggregateRule(const TargetDescription& target, Agni::Abi abi) -> CAggregateRule
{
    switch (X86Convention(target, abi))
    {
    case Agni::Abi::SysV64:
        return CAggregateRule::SysV;
    case Agni::Abi::Win64:
    case Agni::Abi::VectorCall:
        return CAggregateRule::Win64;
    case Agni::Abi::C:
    case Agni::Abi::EfiApi:
        return ResolveCAggregateRule(target);
    }
    return ResolveCAggregateRule(target);
}
auto CExtendsSmallIntegers(const TargetDescription& target, Agni::Abi abi) -> bool
{
    switch (X86Convention(target, abi))
    {
    case Agni::Abi::SysV64:
        return true;
    case Agni::Abi::Win64:
    case Agni::Abi::VectorCall:
        return false;
    case Agni::Abi::C:
    case Agni::Abi::EfiApi:
        return CExtendsSmallIntegers(target);
    }
    return CExtendsSmallIntegers(target);
}
auto AbiCallConv(const TargetDescription& target, Agni::Abi abi) -> unsigned
{
    const Agni::Abi k_Own = X86Convention(target, Agni::Abi::C);
    const Agni::Abi k_Wanted = X86Convention(target, abi);
    if (k_Wanted == k_Own)
    {
        return 0;
    }
    switch (k_Wanted)
    {
    case Agni::Abi::SysV64:
        return 78; // LLVMX8664SysVCallConv
    case Agni::Abi::Win64:
        return 79; // LLVMWin64CallConv
    case Agni::Abi::VectorCall:
        return 80; // LLVMX86VectorCallCallConv
    case Agni::Abi::C:
    case Agni::Abi::EfiApi:
        return 0;
    }
    return 0;
}
auto TargetDescription::Family(std::string_view familyName) const -> bool
{
    return familyName == "posix" ? std::string_view(m_Os) == "linux" || std::string_view(m_Os) == "macos"
                                 : familyName == "windows" && std::string_view(m_Os) == "windows";
}
auto TargetDescriptions() -> std::span<const TargetDescription>
{
    return k_Targets;
}
auto FindTarget(std::string_view name) -> const TargetDescription*
{
    for (const auto& target : k_Targets)
    {
        if (target.m_Name == name)
        {
            return &target;
        }
    }
    return nullptr;
}
auto HostTarget() noexcept -> const TargetDescription&
{
#if defined(_WIN32) && (defined(_M_X64) || defined(__x86_64__))
    return k_Targets[0];
#elif defined(__linux__) && defined(__x86_64__)
    return k_Targets[1];
#elif defined(__APPLE__) && defined(__aarch64__)
    return k_Targets[2];
#elif defined(_WIN32) && (defined(_M_ARM64) || defined(__aarch64__))
    return k_Targets[3];
#elif defined(__linux__) && defined(__aarch64__)
    return k_Targets[4];
#elif defined(__APPLE__) && defined(__x86_64__)
    return k_Targets[5];
#else
    static constexpr TargetDescription k_Unavailable{
        "unsupported", "unsupported", "unsupported", "unsupported", "unsupported", "unsupported", 0};
    return k_Unavailable;
#endif
}
auto ResolveDefaultTarget(std::string_view bundledDefault) noexcept -> const TargetDescription&
{
    if (!bundledDefault.empty())
    {
        if (const TargetDescription* const k_Found = FindTarget(bundledDefault))
        {
            return *k_Found;
        }
    }
    return HostTarget();
}
namespace
{
[[nodiscard]]
auto IsSupportedNativeHostProfile(const TargetDescription& target) noexcept -> bool
{
    if (target.m_Os == nullptr || target.m_Arch == nullptr || target.m_PointerBits != 64)
    {
        return false;
    }
    const std::string_view k_Os = target.m_Os;
    const std::string_view k_Arch = target.m_Arch;
    return (k_Os == "windows" && k_Arch == "x86_64") ||
           (k_Os == "linux" && (k_Arch == "x86_64" || k_Arch == "aarch64"));
}
} // namespace
auto TargetLinkFlavor(const TargetDescription& target) noexcept -> LinkFlavor
{
    if (target.m_Name == nullptr || target.m_Os == nullptr || target.m_LlvmTriple == nullptr ||
        std::string_view(target.m_Name) == "unsupported" || std::string_view(target.m_LlvmTriple).empty())
    {
        return LinkFlavor::None;
    }
    const std::string_view k_Triple = target.m_LlvmTriple;
    const std::string_view k_Abi = target.m_Abi != nullptr ? target.m_Abi : "";
    const std::string_view k_Env = target.m_Environment != nullptr ? target.m_Environment : "";
    switch (ObjectFormatForTriple(k_Triple))
    {
    case ObjectFormat::Coff:
        if (k_Abi == "gnu" || k_Env == "gnu" || k_Env == "ucrt" || k_Env == "mingw" || k_Triple.ends_with("-gnu") ||
            k_Triple.ends_with("-mingw32"))
        {
            return LinkFlavor::CoffGnu;
        }
        return LinkFlavor::CoffMsvc;
    case ObjectFormat::Elf:
        return LinkFlavor::ElfGnu;
    case ObjectFormat::MachO:
        return LinkFlavor::MachO;
    }
    return LinkFlavor::None;
}
auto IsHostTarget(const TargetDescription& target, const TargetDescription& host) noexcept -> bool
{
    return target.m_Name != nullptr && host.m_Name != nullptr &&
           std::string_view(target.m_Name) == std::string_view(host.m_Name) &&
           std::string_view(target.m_Name) != "unsupported";
}
auto IsHostTarget(const TargetDescription& target) noexcept -> bool
{
    return IsHostTarget(target, HostTarget());
}
auto CanRunOnHost(const TargetDescription& target, const TargetDescription& host) noexcept -> bool
{
    if (target.m_Name == nullptr || host.m_Name == nullptr || target.m_Os == nullptr || host.m_Os == nullptr ||
        target.m_Arch == nullptr || host.m_Arch == nullptr)
    {
        return false;
    }
    const std::string_view k_TargetName = target.m_Name;
    const std::string_view k_HostName = host.m_Name;
    if (k_TargetName.empty() || k_TargetName == "unsupported" || k_HostName.empty() || k_HostName == "unsupported")
    {
        return false;
    }
    return std::string_view(target.m_Os) == std::string_view(host.m_Os) &&
           std::string_view(target.m_Arch) == std::string_view(host.m_Arch) &&
           target.m_PointerBits == host.m_PointerBits && IsSupportedNativeHostProfile(target);
}
auto CanRunOnHost(const TargetDescription& target) noexcept -> bool
{
    return CanRunOnHost(target, HostTarget());
}
auto AllowsHostCpu(const TargetDescription& target, const TargetDescription& host) noexcept -> bool
{
    return IsHostTarget(target, host) && IsSupportedNativeHostProfile(target);
}
auto AllowsHostCpu(const TargetDescription& target) noexcept -> bool
{
    return AllowsHostCpu(target, HostTarget());
}
auto CanEmitObject(const TargetDescription& target) noexcept -> bool
{
    if (target.m_Name == nullptr || target.m_Os == nullptr || target.m_Arch == nullptr || target.m_Abi == nullptr ||
        target.m_Environment == nullptr || target.m_LlvmTriple == nullptr)
    {
        return false;
    }
    const std::string_view k_Name = target.m_Name;
    const std::string_view k_Triple = target.m_LlvmTriple;
    if (k_Name.empty() || k_Name == "unsupported" || k_Triple.empty() || target.m_PointerBits != 64)
    {
        return false;
    }
    return TargetPredicateValue("os", target.m_Os) && TargetPredicateValue("arch", target.m_Arch) &&
           !std::string_view(target.m_Abi).empty() && !std::string_view(target.m_Environment).empty();
}
auto ResolveLinkSupport(const TargetDescription& target, const TargetDescription& host, bool hasVerifiedSdk) noexcept
    -> LinkSupport
{
    if (!CanEmitObject(target))
    {
        return LinkSupport::Unavailable;
    }
    if (AllowsHostCpu(target, host))
    {
        return LinkSupport::HostNative;
    }
    return hasVerifiedSdk ? LinkSupport::ExternalSdk : LinkSupport::Unavailable;
}
auto ResolveLinkSupport(const TargetDescription& target, bool hasVerifiedSdk) noexcept -> LinkSupport
{
    return ResolveLinkSupport(target, HostTarget(), hasVerifiedSdk);
}
auto ResolveExecution(const TargetDescription& target, const TargetDescription& host, bool hasExplicitRunner) noexcept
    -> ExecutionSupport
{
    if (!CanEmitObject(target))
    {
        return ExecutionSupport::Unavailable;
    }
    if (CanRunOnHost(target, host))
    {
        return ExecutionSupport::Direct;
    }
    return hasExplicitRunner ? ExecutionSupport::Emulator : ExecutionSupport::Unavailable;
}
auto ResolveExecution(const TargetDescription& target, bool hasExplicitRunner) noexcept -> ExecutionSupport
{
    return ResolveExecution(target, HostTarget(), hasExplicitRunner);
}
auto NativeTargetAvailable(const TargetDescription& target) -> bool
{
    return ResolveLinkSupport(target, HostTarget(), false) == LinkSupport::HostNative;
}
auto TargetDescriptionJson(const TargetDescription& target) -> std::string
{
    std::ostringstream output;
    output << "{\"name\":" << Agni::Support::JsonString(target.m_Name)
           << ",\"os\":" << Agni::Support::JsonString(target.m_Os)
           << ",\"arch\":" << Agni::Support::JsonString(target.m_Arch)
           << ",\"abi\":" << Agni::Support::JsonString(target.m_Abi)
           << ",\"environment\":" << Agni::Support::JsonString(target.m_Environment)
           << ",\"llvm_triple\":" << Agni::Support::JsonString(target.m_LlvmTriple)
           << ",\"pointer_bits\":" << target.m_PointerBits << ",\"families\":[";
    if (target.Family("posix"))
    {
        output << "\"posix\"";
    }
    else if (target.Family("windows"))
    {
        output << "\"windows\"";
    }
    output << "]}";
    return output.str();
}
namespace
{
// H5.1 (D-H5.2): every value a predicate accepts, including ones no profile has yet (they
// evaluate false).
struct PredicateValues
{
    std::string_view m_Predicate;
    std::array<std::string_view, 6> m_Values;
};
constexpr PredicateValues k_PredicateValues[] = {{"os", {"windows", "linux", "macos", "none", "uefi"}},
                                                 {"arch", {"x86_64", "aarch64", "riscv64"}},
                                                 {"family", {"posix", "windows", "freestanding"}},
                                                 {"abi", {"msvc", "sysv", "aapcs64", "darwin", "efiapi", "gnu"}},
                                                 {"env", {"msvc", "gnu", "ucrt", "darwin", "none"}},
                                                 {"endian", {"little", "big"}},
                                                 {"pointer_width", {"16", "32", "64"}}};
} // namespace
auto TargetPredicateValue(std::string_view predicate, std::string_view value) -> bool
{
    if (predicate == "build::profile" || predicate == "build::feature")
    {
        return ValidBuildName(value);
    }
    if (predicate == "feature")
    {
        return ValidTargetFeatureName(value); // H5.2 (D-C308)
    }
    for (const auto& row : k_PredicateValues)
    {
        if (row.m_Predicate == predicate)
        {
            return !value.empty() && std::find(row.m_Values.begin(), row.m_Values.end(), value) != row.m_Values.end();
        }
    }
    return false;
}
auto ConditionPredicate(std::string_view name) -> bool
{
    return name == "build::profile" || name == "build::feature" || name == "build::test" || name == "feature" ||
           std::any_of(std::begin(k_PredicateValues), std::end(k_PredicateValues),
                       [&](const PredicateValues& row)
                       {
                           return row.m_Predicate == name;
                       });
}
auto ValidBuildName(std::string_view name) -> bool
{
    if (name.empty() || name.size() > k_MaxBuildName)
    {
        return false;
    }
    return std::all_of(name.begin(), name.end(),
                       [](char c)
                       {
                           return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-';
                       });
}
namespace
{
// H5.2 (D-H5.4): one CPU of an architecture and the features it enables directly (implications
// close over them). x86_64 levels follow the x86-64 psABI (`clang -march=x86-64-vN -dM -E`).
struct CpuRow
{
    std::string_view m_Arch, m_Name;
    std::array<std::string_view, 32> m_Features;
};
constexpr CpuRow k_CpuRows[] = {
    {"x86_64", "x86-64", {"cmov", "cx8", "fxsr", "mmx", "sse", "sse2"}},
    {"x86_64",
     "x86-64-v2",
     {"cmov", "cx8", "fxsr", "mmx", "sse", "sse2", "cx16", "sahf", "popcnt", "sse3", "sse4.1", "sse4.2", "ssse3"}},
    {"x86_64", "x86-64-v3", {"cmov",   "cx8",  "fxsr",   "mmx",    "sse",   "sse2", "cx16", "sahf",
                             "popcnt", "sse3", "sse4.1", "sse4.2", "ssse3", "avx",  "avx2", "bmi",
                             "bmi2",   "f16c", "fma",    "lzcnt",  "movbe", "xsave"}},
    {"x86_64", "x86-64-v4", {"cmov",  "cx8",     "fxsr",     "mmx",      "sse",      "sse2",    "cx16",
                             "sahf",  "popcnt",  "sse3",     "sse4.1",   "sse4.2",   "ssse3",   "avx",
                             "avx2",  "bmi",     "bmi2",     "f16c",     "fma",      "lzcnt",   "movbe",
                             "xsave", "avx512f", "avx512bw", "avx512cd", "avx512dq", "avx512vl"}},
    {"aarch64", "generic", {"neon", "fp-armv8"}},
    {"aarch64", "apple-m1", {"neon", "fp-armv8", "crc", "aes", "sha2", "lse", "rdm", "dotprod", "fullfp16", "rcpc"}},
};
// A known feature and what it implies (one step; the closure follows the chain).
struct FeatureRow
{
    std::string_view m_Arch, m_Name;
    std::array<std::string_view, 12> m_Implies;
};
// Every feature tag scripts/gen_arch_intrinsics.py emits must be a row here and in
// runtime_feature_bit (test_vendor_intrinsics_tags_guardable), else E0851 asks for a guard
// that E0802 refuses. Implies mirror LLVM X86.td (only names this table knows).
constexpr FeatureRow k_FeatureRows[] = {
    {"x86_64", "cmov", {}},
    {"x86_64", "cx8", {}},
    {"x86_64", "fxsr", {}},
    {"x86_64", "mmx", {}},
    {"x86_64", "sse", {}},
    {"x86_64", "sse2", {"sse"}},
    {"x86_64", "sse3", {"sse2"}},
    {"x86_64", "ssse3", {"sse3"}},
    {"x86_64", "sse4.1", {"ssse3"}},
    {"x86_64", "sse4.2", {"sse4.1", "crc32", "popcnt"}},
    {"x86_64", "crc32", {}},
    {"x86_64", "cx16", {"cx8"}},
    {"x86_64", "sahf", {}},
    {"x86_64", "popcnt", {}},
    {"x86_64", "avx", {"sse4.2", "xsave"}},
    {"x86_64", "avx2", {"avx"}},
    {"x86_64", "fma", {"avx"}},
    {"x86_64", "f16c", {"avx"}},
    {"x86_64", "bmi", {}},
    {"x86_64", "bmi2", {}},
    {"x86_64", "lzcnt", {}},
    {"x86_64", "movbe", {}},
    {"x86_64", "xsave", {}},
    {"x86_64", "avx512f", {"avx2", "fma", "f16c"}},
    {"x86_64", "avx512bw", {"avx512f"}},
    {"x86_64", "avx512cd", {"avx512f"}},
    {"x86_64", "avx512dq", {"avx512f"}},
    {"x86_64", "avx512vl", {"avx512f"}},
    {"x86_64", "avx512vnni", {"avx512f"}},
    {"x86_64", "avx512ifma", {"avx512f"}},
    {"x86_64", "avx512vbmi", {"avx512bw"}},
    {"x86_64", "avx512vbmi2", {"avx512bw"}},
    {"x86_64", "avx512bitalg", {"avx512bw"}},
    {"x86_64", "avx512fp16", {"avx512bw"}},
    {"x86_64", "avx512bmm", {"avx512bw"}},
    {"x86_64", "avx512bf16", {"avx512bw"}},
    {"x86_64", "avx512vpopcntdq", {"avx512f"}},
    {"x86_64",
     "avx10.1",
     {"avx512cd", "avx512vbmi", "avx512ifma", "avx512vnni", "avx512vbmi2", "avx512bitalg", "avx512fp16", "avx512vl",
      "avx512dq", "avx512bf16", "avx512vpopcntdq"}},
    {"x86_64", "avx10.2", {"avx10.1"}},
    {"x86_64", "avxvnni", {"avx2"}},
    {"x86_64", "avxifma", {"avx2"}},
    {"x86_64", "avxneconvert", {"avx2"}},
    {"x86_64", "sha512", {"avx2"}},
    {"x86_64", "sm3", {"avx"}},
    {"x86_64", "sm4", {"avx2"}},
    {"x86_64", "movrs", {}},
    {"x86_64", "aes", {"sse2"}},
    {"x86_64", "pclmul", {"sse2"}},
    {"x86_64", "sha", {"sse2"}},
    {"x86_64", "gfni", {"sse2"}},
    {"x86_64", "vaes", {"avx2", "aes"}},
    {"x86_64", "vpclmulqdq", {"avx", "pclmul"}},
    {"x86_64", "rdrnd", {}},
    {"x86_64", "rdseed", {}},
    {"x86_64", "adx", {}},
    {"aarch64", "fp-armv8", {}},
    {"aarch64", "neon", {"fp-armv8"}},
    {"aarch64", "crc", {}},
    {"aarch64", "aes", {"neon"}},
    {"aarch64", "sha2", {"neon"}},
    {"aarch64", "lse", {}},
    {"aarch64", "rdm", {"neon"}},
    {"aarch64", "dotprod", {"neon"}},
    {"aarch64", "fullfp16", {"fp-armv8"}},
    {"aarch64", "rcpc", {}},
};
auto FindCpu(const TargetDescription& target, std::string_view cpu) -> const CpuRow*
{
    for (const auto& row : k_CpuRows)
    {
        if (row.m_Arch == target.m_Arch && row.m_Name == cpu)
        {
            return &row;
        }
    }
    return nullptr;
}
auto FindFeature(const TargetDescription& target, std::string_view name) -> const FeatureRow*
{
    for (const auto& row : k_FeatureRows)
    {
        if (row.m_Arch == target.m_Arch && row.m_Name == name)
        {
            return &row;
        }
    }
    return nullptr;
}
// Adds `name` and everything it implies.
void EnableFeature(const TargetDescription& target, std::string_view name, std::vector<std::string>& set)
{
    std::vector<std::string_view> work{name};
    while (!work.empty())
    {
        const auto k_Next = work.back();
        work.pop_back();
        if (k_Next.empty() || std::find(set.begin(), set.end(), k_Next) != set.end())
        {
            continue;
        }
        set.emplace_back(k_Next);
        if (const auto* row = FindFeature(target, k_Next))
        {
            work.insert(work.end(), row->m_Implies.begin(), row->m_Implies.end());
        }
    }
}
// Whether `feature` implies `name` (directly or through the chain).
auto Implies(const TargetDescription& target, std::string_view feature, std::string_view name) -> bool
{
    std::vector<std::string> closure;
    EnableFeature(target, feature, closure);
    return feature != name && std::find(closure.begin(), closure.end(), name) != closure.end();
}
} // namespace
auto DefaultTargetCpu(const TargetDescription& target) -> const char*
{
    return std::string_view(target.m_Arch) == "x86_64" ? "x86-64" : "generic";
}
auto KnownTargetFeature(const TargetDescription& target, std::string_view name) -> bool
{
    return FindFeature(target, name) != nullptr;
}
auto TargetFeatureClosure(const TargetDescription& target, const std::vector<std::string>& names)
    -> std::vector<std::string>
{
    std::vector<std::string> set;
    for (const auto& name : names)
    {
        EnableFeature(target, name, set);
    }
    return set;
}
auto RuntimeFeatureBit(const TargetDescription& target, std::string_view name) -> int
{
    // Keep in the order of runtime/cpu.c `agni_cpu_feature_names` (the bit = the index).
    static constexpr std::string_view k_X86Detected[] = {
        "sse3", "ssse3", "sse4.1", "sse4.2", "popcnt", "avx", "avx2", "fma", "f16c", "bmi", "bmi2", "lzcnt", "movbe",
        "xsave", "avx512f", "avx512bw", "avx512cd", "avx512dq", "avx512vl", "avx512vnni", "aes", "pclmul", "sha",
        "gfni", "vaes", "vpclmulqdq", "rdrnd", "rdseed", "adx", "cx16", "sahf",
        // H7.5 review: every tag the generated vendor rows carry.
        "crc32", "avx512ifma", "avx512vbmi", "avx512vbmi2", "avx512bitalg", "avx512fp16", "avx512bmm", "avx10.1",
        "avx10.2", "avxvnni", "avxifma", "avxneconvert", "sha512", "sm3", "sm4", "movrs", "avx512bf16",
        "avx512vpopcntdq"};
    // H7.4 slice 2: getauxval (Linux) / sysctlbyname (macOS) / IsProcessorFeaturePresent.
    static constexpr std::string_view k_Aarch64Detected[] = {"fp-armv8", "neon", "crc",     "aes",      "sha2",
                                                             "lse",      "rdm",  "dotprod", "fullfp16", "rcpc"};
    const std::string_view k_Arch = target.m_Arch;
    const std::span<const std::string_view> k_Detected =
        k_Arch == "x86_64"    ? std::span<const std::string_view>(k_X86Detected)
        : k_Arch == "aarch64" ? std::span<const std::string_view>(k_Aarch64Detected)
                              : std::span<const std::string_view>();
    for (size_t i = 0; i < k_Detected.size(); ++i)
    {
        if (k_Detected[i] == name)
        {
            return static_cast<int>(i);
        }
    }
    return -1;
}
auto ValidTargetFeatureName(std::string_view name) -> bool
{
    if (name.empty() || name.size() > k_MaxBuildName)
    {
        return false;
    }
    return std::all_of(name.begin(), name.end(),
                       [](char c)
                       {
                           return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.';
                       });
}
auto TargetConfigError(const TargetDescription& target, std::string_view cpu, const std::vector<std::string>& changes)
    -> std::string
{
    if (cpu == "native")
    {
        if (!AllowsHostCpu(target))
        {
            return "`native` CPU is only supported for the host target (" + std::string(HostTarget().m_Name) +
                   ") [cpu_native_cross]";
        }
    }
    else if (!cpu.empty() && !FindCpu(target, cpu))
    {
        std::string known;
        for (const auto& row : k_CpuRows)
        {
            if (row.m_Arch == target.m_Arch)
            {
                known += (known.empty() ? "" : ", ") + std::string(row.m_Name);
            }
        }
        return "unknown CPU for target " + std::string(target.m_Name) + "; CPUs are " + known;
    }
    if (changes.size() > k_MaxTargetFeatureChanges)
    {
        return "at most " + std::to_string(k_MaxTargetFeatureChanges) + " target feature changes";
    }
    for (const auto& change : changes)
    {
        if (change.size() < 2 || (change[0] != '+' && change[0] != '-'))
        {
            return "a target feature change is `+name` or `-name`";
        }
        if (!FindFeature(target, std::string_view(change).substr(1)))
        {
            return "unknown target feature for target " + std::string(target.m_Name) +
                   " (names follow LLVM: avx2, sse4.2, neon, ..)";
        }
        // The psABI passes and returns floats in vector registers: dropping them would make
        // LLVM fail codegen on any float function.
        const auto k_Name = std::string_view(change).substr(1);
        const bool k_X86 = std::string_view(target.m_Arch) == "x86_64";
        if (change[0] == '-' &&
            (k_X86 ? (k_Name == "sse" || k_Name == "sse2") : (k_Name == "neon" || k_Name == "fp-armv8")))
        {
            return "target feature `" + std::string(k_Name) + "` cannot be removed: the " + std::string(target.m_Arch) +
                   " ABI passes floats in " + (k_X86 ? "SSE" : "NEON / FP") + " registers";
        }
    }
    return {};
}
namespace
{
void ApplyFeatureChanges(const TargetDescription& target, const std::vector<std::string>& changes,
                         std::vector<std::string>& set)
{
    for (const auto& change : changes)
    {
        const auto k_Name = std::string_view(change).substr(1);
        if (change.front() == '+')
        {
            EnableFeature(target, k_Name, set);
        }
        else
        {
            std::erase_if(set,
                          [&](const std::string& feature)
                          {
                              return feature == k_Name || Implies(target, feature, k_Name);
                          });
        }
    }
}
auto ResolvedHostFeatureSet(const TargetDescription& target, std::string_view resolvedFeatures,
                            const std::vector<std::string>& changes) -> std::vector<std::string>
{
    std::vector<std::string> set;
    for (size_t at = 0; at < resolvedFeatures.size();)
    {
        const size_t k_Comma = std::min(resolvedFeatures.find(',', at), resolvedFeatures.size());
        const auto k_Token = resolvedFeatures.substr(at, k_Comma - at);
        if (k_Token.size() > 1 && k_Token.front() == '+' && FindFeature(target, k_Token.substr(1)))
        {
            EnableFeature(target, k_Token.substr(1), set);
        }
        at = k_Comma + 1;
    }
    ApplyFeatureChanges(target, changes, set);
    std::sort(set.begin(), set.end());
    return set;
}
void AppendExplicitRemovals(const TargetDescription& target, const std::vector<std::string>& set,
                            const std::vector<std::string>& changes, std::string& text)
{
    for (const auto& row : k_FeatureRows)
    {
        if (row.m_Arch == target.m_Arch && std::find(set.begin(), set.end(), row.m_Name) == set.end() &&
            std::any_of(changes.begin(), changes.end(),
                        [&](const std::string& change)
                        {
                            const auto k_Removed = std::string_view(change).substr(1);
                            return change.front() == '-' &&
                                   (k_Removed == row.m_Name || Implies(target, row.m_Name, k_Removed));
                        }))
        {
            text += (text.empty() ? "-" : ",-") + std::string(row.m_Name);
        }
    }
}
} // namespace
auto StaticTargetFeatures(const TargetDescription& target, std::string_view cpu,
                          const std::vector<std::string>& changes) -> std::vector<std::string>
{
    std::vector<std::string> set;
    if (const auto* row = FindCpu(target, cpu.empty() ? DefaultTargetCpu(target) : cpu))
    {
        for (const auto k_Feature : row->m_Features)
        {
            EnableFeature(target, k_Feature, set);
        }
    }
    ApplyFeatureChanges(target, changes, set);
    std::sort(set.begin(), set.end());
    return set;
}
auto LlvmTargetCpu(const struct BuildConfig& build) -> std::string
{
    if (!build.m_ResolvedCpu.empty())
    {
        return build.m_ResolvedCpu;
    }
    return build.m_Cpu.empty() ? DefaultTargetCpu(*build.m_Target) : build.m_Cpu;
}
auto LlvmTargetFeatures(const struct BuildConfig& build) -> std::string
{
    if (build.m_Cpu.empty() && build.m_TargetFeatureChanges.empty())
    {
        return {};
    }
    if (build.m_Cpu == "native" && !build.m_ResolvedFeatures.empty())
    {
        std::string text = build.m_ResolvedFeatures;
        if (build.m_TargetFeatureChanges.empty())
        {
            return text;
        }
        const auto k_Set =
            ResolvedHostFeatureSet(*build.m_Target, build.m_ResolvedFeatures, build.m_TargetFeatureChanges);
        std::vector<std::string> added;
        for (const auto& change : build.m_TargetFeatureChanges)
        {
            if (change.front() == '+')
            {
                EnableFeature(*build.m_Target, std::string_view(change).substr(1), added);
            }
        }
        for (const auto& feature : added)
        {
            text += (text.empty() ? "+" : ",+") + feature;
        }
        AppendExplicitRemovals(*build.m_Target, k_Set, build.m_TargetFeatureChanges, text);
        return text;
    }
    const auto k_Set = StaticTargetFeatures(*build.m_Target, build.m_Cpu, build.m_TargetFeatureChanges);
    std::string text;
    for (const auto& feature : k_Set)
    {
        text += (text.empty() ? "+" : ",+") + feature;
    }
    // Removals stay explicit: LLVM's CPU model may enable more than the table lists.
    AppendExplicitRemovals(*build.m_Target, k_Set, build.m_TargetFeatureChanges, text);
    return text;
}
auto LlvmFunctionFeatures(const struct BuildConfig& build, const std::vector<std::string>& added) -> std::string
{
    auto text = LlvmTargetFeatures(build);
    for (const auto& name : added)
    {
        text += (text.empty() ? "+" : ",+") + name;
    }
    return text;
}
auto BuildConfig::TargetFeature(std::string_view name) const -> bool
{
    const auto k_Set = (m_Cpu == "native" && !m_ResolvedFeatures.empty())
                           ? ResolvedHostFeatureSet(*m_Target, m_ResolvedFeatures, m_TargetFeatureChanges)
                           : StaticTargetFeatures(*m_Target, m_Cpu, m_TargetFeatureChanges);
    return std::find(k_Set.begin(), k_Set.end(), name) != k_Set.end();
}
auto BuildConfig::Profile(std::string_view name) const -> bool
{
    return std::find(m_Profiles.begin(), m_Profiles.end(), name) != m_Profiles.end();
}
auto BuildConfig::Feature(std::string_view name) const -> bool
{
    return std::find(m_Features.begin(), m_Features.end(), name) != m_Features.end();
}
auto MakeBuildConfig(const TargetDescription& target, const std::string& profile, bool release,
                     std::vector<std::string> features, std::vector<std::string> declared, bool checkDeclared,
                     std::string cpu, std::vector<std::string> targetFeatureChanges) -> BuildConfig
{
    struct BuildConfig build{&target};
    if (cpu != DefaultTargetCpu(target) || !targetFeatureChanges.empty())
    {
        build.m_Cpu = std::move(cpu);
    }
    build.m_TargetFeatureChanges = std::move(targetFeatureChanges);
    const std::string k_Base = release ? "release" : "dev";
    build.m_Profiles = {profile.empty() ? k_Base : profile};
    if (!profile.empty() && profile != "dev" && profile != "release")
    {
        build.m_Profiles.push_back(k_Base);
    }
    std::sort(features.begin(), features.end());
    if (checkDeclared || !declared.empty())
    {
        build.m_FeaturesDeclared = true;
        declared.insert(declared.end(), features.begin(), features.end());
        std::sort(declared.begin(), declared.end());
        declared.erase(std::unique(declared.begin(), declared.end()), declared.end());
        build.m_DeclaredFeatures = std::move(declared);
    }
    build.m_Features = std::move(features);
    return build;
}
auto BuildConfig::ForPackage(std::string_view id, std::optional<BuildConfig>& storage) const -> const BuildConfig&
{
    if (m_Packages.empty())
    {
        return *this;
    }
    // Only the small shared fields are copied; the per-package sets come from `packages`.
    auto& result = storage.emplace();
    result.m_Target = m_Target;
    result.m_Profiles = m_Profiles;
    result.m_Cpu = m_Cpu;
    result.m_TargetFeatureChanges = m_TargetFeatureChanges;
    result.m_ResolvedCpu = m_ResolvedCpu;
    result.m_ResolvedFeatures = m_ResolvedFeatures;
    result.m_FeaturesDeclared = true;
    result.m_TestBuild = m_TestBuild;
    const auto k_Found = std::lower_bound(m_Packages.begin(), m_Packages.end(), id,
                                          [](const PackageFeatures& entry, std::string_view key)
                                          {
                                              return entry.m_Id < key;
                                          });
    if (k_Found != m_Packages.end() && k_Found->m_Id == id)
    {
        result.m_Features = k_Found->m_Features;
        result.m_DeclaredFeatures = k_Found->m_Declared;
    }
    return result;
}
auto TargetConfigKey(const struct BuildConfig& build) -> std::string
{
    if (build.m_Cpu.empty() && build.m_TargetFeatureChanges.empty())
    {
        return {};
    }
    const std::string_view k_CpuName =
        build.m_Cpu.empty() ? std::string_view(DefaultTargetCpu(*build.m_Target)) : std::string_view(build.m_Cpu);
    std::string key = "build=cpu:" + std::string(k_CpuName) + ";target-features:";
    for (size_t i = 0; i < build.m_TargetFeatureChanges.size(); ++i)
    {
        key += (i ? "," : "") + build.m_TargetFeatureChanges[i];
    }
    return key;
}
auto BuildConditionsKey(const struct BuildConfig& build) -> std::string
{
    const bool k_DefaultProfile =
        build.m_Profiles.size() == 1 && (build.m_Profiles[0] == "dev" || build.m_Profiles[0] == "release");
    if (k_DefaultProfile && build.m_Features.empty() && build.m_DeclaredFeatures.empty())
    {
        return {};
    }
    std::string key = "profile:";
    for (size_t i = 0; i < build.m_Profiles.size(); ++i)
    {
        key += (i ? ">" : "") + build.m_Profiles[i];
    }
    key += ";features:";
    for (size_t i = 0; i < build.m_Features.size(); ++i)
    {
        key += (i ? "," : "") + build.m_Features[i];
    }
    if (build.m_FeaturesDeclared)
    {
        key += ";declared:";
        for (size_t i = 0; i < build.m_DeclaredFeatures.size(); ++i)
        {
            key += (i ? "," : "") + build.m_DeclaredFeatures[i];
        }
    }
    return key;
}
} // namespace Agni
