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
    Require(k_All.size() == 6, "target catalog must document every configured analysis profile");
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
    // L1: capability split matrix across all 6 profiles x 3 supported hosts.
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
                Require(IsHostTarget(target, *host) == k_Same, "IsHostTarget must match exact host profile");
                Require(AllowsHostCpu(target, *host) == k_Same,
                        "AllowsHostCpu must permit host profile only on supported hosts");
                Require(CanEmitObject(target), "all 6 configured profiles must support object emission");
                Require(ResolveLinkSupport(target, *host, false) ==
                            (k_Same ? LinkSupport::HostNative : LinkSupport::Unavailable),
                        "ResolveLinkSupport without SDK must allow native host only");
                Require(ResolveLinkSupport(target, *host, true) ==
                            (k_Same ? LinkSupport::HostNative : LinkSupport::ExternalSdk),
                        "ResolveLinkSupport with verified SDK must expose ExternalSdk for foreign targets");
                Require(ResolveExecution(target, *host, false) ==
                            (k_Same ? ExecutionSupport::Direct : ExecutionSupport::Unavailable),
                        "ResolveExecution without explicit runner must never fall back on foreign targets");
                Require(ResolveExecution(target, *host, true) ==
                            (k_Same ? ExecutionSupport::Direct : ExecutionSupport::Emulator),
                        "ResolveExecution with explicit runner must select Emulator for foreign targets");
            }
        }
        const TargetDescription k_Unknown{"unknown-none", "none", "unknown", "none", "none", "", 0, ""};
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
