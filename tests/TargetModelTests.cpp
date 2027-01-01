#include "model/Annotation.hpp"
#include "Noop.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"
#include "syntax/Lexer.hpp"
#include "syntax/Parser.hpp"
#include "syntax/Selection.hpp"
#include "Target.hpp"
#include "target/ObjectFormat.hpp"

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace
{
void Require(bool condition, const char* message)
{
    if (!condition)
    {
        std::fprintf(stderr, "Target model test failed: %s\n", message);
        std::fflush(stderr);
        std::_Exit(1);
    }
}
void Run()
{
    using namespace Agni;
    const auto k_All = TargetDescriptions();
    Require(k_All.size() == 7, "target catalog must document every configured analysis profile");
    for (const auto& target : k_All)
    {
        Require(FindTarget(target.m_Name) == &target, "target lookup must retain canonical identity");
        Require(target.m_PointerBits == 64, "current compiler target profiles require 64-bit pointers");
        Require(TargetPredicateValue("os", target.m_Os), "every target OS must be a known predicate value");
        Require(TargetPredicateValue("arch", target.m_Arch),
                "every target architecture must be a known predicate value");
        Require(!std::string_view(target.m_Abi).empty() && !std::string_view(target.m_Environment).empty(),
                "target profiles require explicit ABI/environment");
        const auto k_Json = TargetDescriptionJson(target);
        Require(k_Json.find("\"os\":") != std::string::npos && k_Json.find("\"families\":") != std::string::npos,
                "shared target reporting must expose OS and families");
        const bool k_Windows = std::string_view(target.m_Os) == "windows";
        Require(target.Family("posix") != k_Windows, "Linux/macOS are POSIX profile members; Windows/MSVC is not");
        Require(target.Family("windows") == k_Windows, "Windows family membership is independent of architecture");
        if (std::string_view(target.m_Name) != HostTarget().m_Name)
        {
            Require(!NativeTargetAvailable(target), "analysis profiles must not claim cross-target native support");
        }
    }
    Require(FindTarget("macos-arm64")->Family("posix"), "macOS OS and POSIX family conditions overlap");
    Require(!FindTarget("win64") && !TargetPredicateValue("os", "win64"),
            "OS identifiers must not encode pointer width");
    Require(!TargetPredicateValue("os", "posix"), "POSIX is a family profile, not an OS");
    // H5.2: `feature` is a predicate now (D-C308: spelling-checked names), so the unknown
    // predicate probe uses `cpu` (a flag / manifest key, never a condition).
    Require(!TargetPredicateValue("cpu", "posix") && !TargetPredicateValue("arch", "guess"),
            "unknown predicates and values must remain distinguishable from target profiles");
    Require(TargetPredicateValue("feature", "sse4.2") && !TargetPredicateValue("feature", "AVX2") &&
                !TargetPredicateValue("feature", ""),
            "feature names are checked by spelling only");
    const char* const k_SelectionSource = R"(module targets;
        @target::os("\u{77}indows") fn selected(){}
        @target::os("linux") fn selected(x:Missing){unknown(x);}
        )";
    const auto k_SpanText = [](const Source& src, const Span& span) -> std::string_view
    {
        Require(span.m_Start <= span.m_End && span.m_End <= src.m_Text.size(), "inactive span must lie within source");
        return std::string_view(src.m_Text).substr(span.m_Start, span.m_End - span.m_Start);
    };
    {
        Source source{"target-layout.agni", k_SelectionSource, {}};
        auto module = Parse(source, Lex(source));
        Require(source.m_Diagnostics.empty() && module.m_Functions.size() == 2,
                "conditional declarations must parse before filtering");
        Require(module.m_Functions[0].m_TargetConditions[0].m_Value == "windows",
                "target strings must decode compile-time escapes");
        std::vector<Span> inactive;
        SelectTarget(source, module, *FindTarget("windows-x64"), inactive);
        Require(module.m_Functions.size() == 1 && inactive.size() == 1,
                "inactive declarations must leave a reusable source range");
        const auto& kept = module.m_Functions[0];
        Require(kept.m_Name == "selected" && kept.m_Parameters.empty() && kept.m_TargetConditions.size() == 1 &&
                    kept.m_TargetConditions[0].m_Value == "windows",
                "windows-x64 selection must retain the windows zero-parameter declaration");
        const std::string_view k_InactiveText = k_SpanText(source, inactive[0]);
        Require(k_InactiveText.find("linux") != std::string_view::npos &&
                    k_InactiveText.find("unknown(x)") != std::string_view::npos &&
                    k_InactiveText.find("\\u{77}indows") == std::string_view::npos,
                "windows-x64 inactive span must identify the excluded linux declaration");
    }
    {
        Source source{"target-layout.agni", k_SelectionSource, {}};
        auto module = Parse(source, Lex(source));
        Require(source.m_Diagnostics.empty() && module.m_Functions.size() == 2,
                "conditional declarations must parse before filtering on reversed target");
        std::vector<Span> inactive;
        SelectTarget(source, module, *FindTarget("linux-x64"), inactive);
        Require(module.m_Functions.size() == 1 && inactive.size() == 1,
                "reversed target selection must leave one active function and one inactive range");
        const auto& kept = module.m_Functions[0];
        Require(kept.m_Name == "selected" && kept.m_Parameters.size() == 1 && kept.m_Parameters[0].m_Name == "x" &&
                    kept.m_TargetConditions.size() == 1 && kept.m_TargetConditions[0].m_Value == "linux",
                "linux-x64 selection must retain the linux declaration with parameter x");
        const std::string_view k_InactiveText = k_SpanText(source, inactive[0]);
        Require(k_InactiveText.find("\\u{77}indows") != std::string_view::npos &&
                    k_InactiveText.find("unknown(x)") == std::string_view::npos,
                "linux-x64 inactive span must identify the excluded windows declaration");
    }
    // HX1.7 (L312): only the key's own sanitizer set asks for the ASan DLL copy. A library or a
    // fuzz target named *address* made every Windows no-op check miss (the DLL never exists).
    const auto& windows = *FindTarget("windows-x64");
    std::error_code tempError;
    const auto k_TempDir = std::filesystem::temp_directory_path(tempError);
    Require(!tempError, "temp directory lookup failed");
    const auto k_Output = k_TempDir / "agni-target-tests-none" / "a.exe";
    for (const char* key : {"libs=address", "libs=x,address", "test libs=address", "fuzzer target=m::address",
                            "thread libs=myaddress", ""})
    {
        Require(!SanitizerRuntimeMissing(windows, key, k_Output),
                "a key part other than the sanitizer set must not need the ASan runtime");
    }
    for (const char* key : {"address", "address,fuzzer", "address test", "address libs=x"})
    {
        Require(SanitizerRuntimeMissing(windows, key, k_Output),
                "an address set without the DLL copy beside the output must relink");
    }
    Require(!SanitizerRuntimeMissing(*FindTarget("linux-x64"), "address", k_Output),
            "only Windows copies the ASan runtime");
    // HX1.5 nit: COMDATs follow the one triple parser (object_format): COFF + ELF yes, Mach-O no.
    for (const char* triple :
         {"x86_64-pc-windows-msvc", "aarch64-pc-windows-msvc", "x86_64-w64-windows-gnu", "x86_64-unknown-linux-gnu",
          "aarch64-unknown-linux-gnu", "x86_64-apple-darwin-elf", "x86_64-windowsx-linux-gnu"})
    {
        Require(TripleHasComdats(triple), "COFF and ELF triples have COMDATs");
    }
    for (const char* triple :
         {"arm64-apple-darwin", "x86_64-apple-darwin", "x86_64-apple-macosx14.0", "aarch64-unknown-ios17"})
    {
        Require(!TripleHasComdats(triple), "Mach-O triples have no COMDATs");
    }
    for (const auto& target : k_All)
    {
        Require(TripleHasComdats(target.m_LlvmTriple) != (std::string_view(target.m_Os) == "macos"),
                "every macOS profile and only those lack COMDATs");
    }
    // R10: `--cpu=native`, `-O3`, and LLVM pass/MC nested timing stages.
    if (NativeTargetAvailable(HostTarget()))
    {
        Require(TargetConfigError(HostTarget(), "native", {}).empty(),
                "native CPU must be accepted on the native host target");
    }
    for (const auto& target : k_All)
    {
        if (!NativeTargetAvailable(target))
        {
            Require(!TargetConfigError(target, "native", {}).empty(),
                    "native CPU must be rejected on non-native / cross targets");
        }
    }
    {
        auto x64Native = MakeBuildConfig(*FindTarget("linux-x64"), "", false, {}, {}, false, "native", {});
        Require(TargetConfigKey(x64Native) == "build=cpu:native;target-features:",
                "target_config_key must keep cpu:native before LLVM resolution");
        x64Native.m_ResolvedCpu = "skylake";
        x64Native.m_ResolvedFeatures = "+sse2,+avx,+avx2";
        Require(TargetConfigKey(x64Native) == "build=cpu:native;target-features:",
                "target_config_key must keep cpu:native even after host resolution");
        Require(LlvmTargetCpu(x64Native) == "skylake", "llvm_target_cpu must prefer resolved_cpu when set");
        Require(x64Native.TargetFeature("avx2") && !x64Native.TargetFeature("avx512f"),
                "target_feature must evaluate against resolved host features");
        const auto k_FnFeats = LlvmFunctionFeatures(x64Native, {"fma"});
        Require(k_FnFeats.find("+avx2") != std::string::npos && k_FnFeats.find("+fma") != std::string::npos,
                "llvm_function_features must preserve host features and append added ones");

        auto arm64Native = MakeBuildConfig(*FindTarget("linux-arm64"), "", false, {}, {}, false, "native", {});
        arm64Native.m_ResolvedCpu = "neoverse-n1";
        arm64Native.m_ResolvedFeatures = "+neon,+crc,+dotprod";
        Require(LlvmTargetCpu(arm64Native) == "neoverse-n1", "llvm_target_cpu must prefer resolved_cpu on arm64");
        Require(arm64Native.TargetFeature("dotprod") && !arm64Native.TargetFeature("sha2"),
                "target_feature must evaluate against resolved arm64 host features");
        const auto k_ArmFnFeats = LlvmFunctionFeatures(arm64Native, {"aes"});
        Require(k_ArmFnFeats.find("+dotprod") != std::string::npos && k_ArmFnFeats.find("+aes") != std::string::npos,
                "llvm_function_features must preserve arm64 host features and append added ones");
    }
    Require(OptOption(3) == "-O3", "opt_option(3) must spell -O3");
    Require(Timings::NestedStage("llvm_passes") && Timings::NestedStage("llvm_mc_emit"),
            "llvm_passes and llvm_mc_emit must be nested timing stages");
    // V-016: `@build::test` / `build::test` zero-arg condition.
    {
        Require(ConditionPredicate("build::test"), "condition_predicate must recognize build::test");
        TargetPredicate testLeaf{"build::test", "", {0, 0}};
        const TargetPredicate k_NotTest{"not", "", {0, 0}, {testLeaf}, TargetPredicate::Kind::Not};
        Require(TargetConditionText(testLeaf) == "build::test", "condition_text for build::test must omit parentheses");
        Require(TargetAnnotationText(testLeaf) == "@build::test",
                "annotation_text for build::test must be @build::test");
        Require(TargetConditionText(k_NotTest) == "not(build::test)",
                "condition_text for not(build::test) must format cleanly");
        const BuildConfig k_NonTest = MakeBuildConfig(HostTarget(), "", false, {}, {});
        BuildConfig testCfg = MakeBuildConfig(HostTarget(), "", false, {}, {});
        testCfg.m_TestBuild = true;
        Require(!EvaluateTarget(testLeaf, k_NonTest) && EvaluateTarget(k_NotTest, k_NonTest),
                "build::test must evaluate false when test_build is false");
        Require(EvaluateTarget(testLeaf, testCfg) && !EvaluateTarget(k_NotTest, testCfg),
                "build::test must evaluate true when test_build is true");
    }
    // L1: capability split matrix across all 7 profiles x 3 supported hosts.
    {
        const auto& winX64 = *FindTarget("windows-x64");
        const auto& linuxX64 = *FindTarget("linux-x64");
        const auto& linuxArm64 = *FindTarget("linux-arm64");
        const TargetDescription* hosts[] = {&winX64, &linuxX64, &linuxArm64};
        for (const auto* host : hosts)
        {
            for (const auto& target : k_All)
            {
                const bool k_Same = std::string_view(target.m_Name) == std::string_view(host->m_Name);
                const bool k_CanRun = std::string_view(target.m_Os) == std::string_view(host->m_Os) &&
                                      std::string_view(target.m_Arch) == std::string_view(host->m_Arch) &&
                                      target.m_PointerBits == host->m_PointerBits;
                Require(IsHostTarget(target, *host) == k_Same, "IsHostTarget must match exact host profile");
                Require(CanRunOnHost(target, *host) == k_CanRun,
                        "CanRunOnHost must match OS/arch/pointer bits on supported hosts");
                Require(AllowsHostCpu(target, *host) == k_Same,
                        "AllowsHostCpu must permit host profile only on supported hosts");
                Require(CanEmitObject(target), "all 7 configured profiles must support object emission");
                Require(ResolveLinkSupport(target, *host, false) ==
                            (k_Same ? LinkSupport::HostNative : LinkSupport::Unavailable),
                        "ResolveLinkSupport without SDK must allow native host only");
                Require(ResolveLinkSupport(target, *host, true) ==
                            (k_Same ? LinkSupport::HostNative : LinkSupport::ExternalSdk),
                        "ResolveLinkSupport with verified SDK must expose ExternalSdk for foreign targets");
                Require(ResolveExecution(target, *host, false) ==
                            (k_CanRun ? ExecutionSupport::Direct : ExecutionSupport::Unavailable),
                        "ResolveExecution without explicit runner must allow direct only when CanRunOnHost");
                Require(ResolveExecution(target, *host, true) ==
                            (k_CanRun ? ExecutionSupport::Direct : ExecutionSupport::Emulator),
                        "ResolveExecution with explicit runner must select Emulator for non-runnable targets");
            }
        }
        // Explicit windows-x64-gnu profile, LinkFlavor, CanRunOnHost vs IsHostTarget, and Win64 LLP64 parity.
        const auto* winGnuPtr = FindTarget("windows-x64-gnu");
        Require(winGnuPtr != nullptr, "windows-x64-gnu profile must exist");
        const auto& winGnu = *winGnuPtr;
        Require(std::string_view(winGnu.m_Os) == "windows" && std::string_view(winGnu.m_Arch) == "x86_64" &&
                    std::string_view(winGnu.m_Abi) == "gnu" && std::string_view(winGnu.m_Environment) == "ucrt" &&
                    std::string_view(winGnu.m_LlvmTriple) == "x86_64-w64-windows-gnu" && winGnu.m_PointerBits == 64 &&
                    std::string_view(winGnu.m_LlvmDatalayout) == std::string_view(winX64.m_LlvmDatalayout),
                "windows-x64-gnu descriptor mismatch");
        Require(std::string_view(winX64.m_Abi) == "msvc" && std::string_view(winX64.m_Environment) == "msvc" &&
                    std::string_view(winX64.m_LlvmTriple) == "x86_64-pc-windows-msvc",
                "windows-x64 MSVC descriptor must remain untouched");
#if defined(_WIN32) && (defined(_M_X64) || defined(__x86_64__))
        Require(std::string_view(HostTarget().m_Name) == "windows-x64",
                "HostTarget on Windows x64 must remain windows-x64 (MSVC)");
        Require(CanRunOnHost(winGnu) && !IsHostTarget(winGnu),
                "Windows x64 host must run windows-x64-gnu without treating it as exact host profile");
#endif
        Require(TargetPredicateValue("abi", "gnu") && TargetPredicateValue("env", "ucrt") &&
                    TargetPredicateValue("env", "gnu"),
                "target predicates must recognize abi(gnu), env(ucrt), and env(gnu)");
        Require(CanRunOnHost(winGnu, winX64) && !IsHostTarget(winGnu, winX64) && !AllowsHostCpu(winGnu, winX64),
                "windows-x64-gnu must be runnable on windows-x64 host while distinct from exact host profile");
        Require(!CanRunOnHost(winGnu, linuxX64), "windows-x64-gnu must not be runnable on linux-x64");
        Require(winGnu.Family("windows") && !winGnu.Family("posix"),
                "windows-x64-gnu must belong to windows family only");

        Require(TargetLinkFlavor(winX64) == LinkFlavor::CoffMsvc, "windows-x64 link flavor must be CoffMsvc");
        Require(TargetLinkFlavor(*FindTarget("windows-arm64")) == LinkFlavor::CoffMsvc,
                "windows-arm64 link flavor must be CoffMsvc");
        Require(TargetLinkFlavor(winGnu) == LinkFlavor::CoffGnu, "windows-x64-gnu link flavor must be CoffGnu");
        Require(TargetLinkFlavor(linuxX64) == LinkFlavor::ElfGnu, "linux-x64 link flavor must be ElfGnu");
        Require(TargetLinkFlavor(linuxArm64) == LinkFlavor::ElfGnu, "linux-arm64 link flavor must be ElfGnu");
        Require(TargetLinkFlavor(*FindTarget("macos-arm64")) == LinkFlavor::MachO,
                "macos-arm64 link flavor must be MachO");
        Require(TargetLinkFlavor(*FindTarget("macos-x64")) == LinkFlavor::MachO, "macos-x64 link flavor must be MachO");

        Require(LinkLibraryArgument(winX64, "foo") == "foo.lib", "CoffMsvc must format library as name.lib");
        Require(LinkLibraryArgument(winGnu, "foo") == "-lfoo", "CoffGnu must format library as -lname");
        Require(LinkLibraryArgument(linuxX64, "foo") == "-lfoo", "ElfGnu must format library as -lname");
        Require(LinkLibraryArgument(linuxArm64, "foo") == "-lfoo", "ElfGnu arm64 must format library as -lname");

        for (const char* cType : {"c_char", "c_schar", "c_uchar", "c_short", "c_ushort", "c_int", "c_uint", "c_long",
                                  "c_ulong", "c_longlong", "c_ulonglong", "c_size", "c_ptrdiff", "c_bool"})
        {
            Require(std::string_view(CScalarType(winGnu, cType)) == std::string_view(CScalarType(winX64, cType)),
                    "windows-x64-gnu must match Win64 LLP64 C scalar types");
        }
        Require(!CExtendsSmallIntegers(winGnu) && CBoolZeroext(winGnu),
                "windows-x64-gnu must match Win64 small-int and bool extension rules");
        Require(ResolveCAggregateRule(winGnu) == CAggregateRule::Win64,
                "windows-x64-gnu must use Win64 aggregate rule");
        for (const Agni::Abi k_Abi :
             {Agni::Abi::C, Agni::Abi::SysV64, Agni::Abi::Win64, Agni::Abi::EfiApi, Agni::Abi::VectorCall})
        {
            Require(AbiUnsupported(winGnu, k_Abi) == AbiUnsupported(winX64, k_Abi),
                    "windows-x64-gnu AbiUnsupported must match Win64");
            Require(AbiCallConv(winGnu, k_Abi) == AbiCallConv(winX64, k_Abi),
                    "windows-x64-gnu AbiCallConv must match Win64");
        }
        Require(std::string_view(DefaultTargetCpu(winGnu)) == "x86-64" && KnownTargetFeature(winGnu, "avx2") &&
                    RuntimeFeatureBit(winGnu, "avx2") == RuntimeFeatureBit(winX64, "avx2"),
                "windows-x64-gnu CPU/feature tables must match x86_64");

        const TargetDescription k_Unknown{"unknown-none", "none", "unknown", "none", "none", "", 0, ""};
        Require(TargetLinkFlavor(k_Unknown) == LinkFlavor::None, "unknown target link flavor must be None");
        Require(!CanEmitObject(k_Unknown), "unknown target must not allow object emission");
        Require(ResolveLinkSupport(k_Unknown, winX64, true) == LinkSupport::Unavailable,
                "unknown target must not allow linking even with SDK flag");
        Require(ResolveExecution(k_Unknown, winX64, true) == ExecutionSupport::Unavailable,
                "unknown target must not allow execution even with runner flag");
        for (const auto& target : k_All)
        {
            if (!AllowsHostCpu(target))
            {
                const auto k_Err = TargetConfigError(target, "native", {});
                Require(k_Err.find("cpu_native_cross") != std::string::npos,
                        "cross --cpu=native error must include cpu_native_cross reason code");
            }
        }
    }
}
} // namespace
auto main() -> int
{
    Run();
    std::puts("Target description tests passed.");
    return 0;
}
