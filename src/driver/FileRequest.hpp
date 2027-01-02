#pragma once

#include <cstddef>
#include <filesystem>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "diagnostics/Diagnostic.hpp"
#include "driver/FileExport.hpp"
#include "driver/PanicGate.hpp"
#include "lowering/api/Options.hpp"
#include "model/LanguageMode.hpp"

namespace Agni
{
struct Source;

// Options for one file-driver attempt. The exporter outlives this request.
// Keep partial settings available to report malformed invocations. No parsed
// program, cache state, or generated artifact belongs to this record.
struct FileRequest
{
    FileRequest(int argc, char* const* argv, const FileExporter& exporter);
    auto ParseOptions(int argc, char* const* argv, Source& source) -> bool;

    // Resolve doc as a check with separate publication. Call only for commands
    // that consume a source file, after handling help, version and capabilities.
    auto ValidateCompilation(Source& source) -> bool;

    [[nodiscard]]
    auto WantsOptInspection() const -> bool
    {
        return !m_OptimizationReportPath.empty() || !m_EmitAsmPath.empty() || !m_EmitOptIrPath.empty() ||
               m_ExplainInlining || m_ExplainVectorization;
    }

    [[nodiscard]]
    auto HasEmitKind(std::string_view kind) const -> bool
    {
        for (const auto& k : m_EmitKinds)
        {
            if (k == kind)
            {
                return true;
            }
        }
        return false;
    }

    bool m_Json = false, m_Release = false, m_TraceResources = false, m_ErrorTraces = false, m_EmitLlvm = false,
         m_EmitObj = false, m_DocCheck = false, m_CheckConventions = false, m_LintCheck = false, m_StrictBuild = false,
         m_DenyWarnings = false, m_EmitStdout = false, m_HotReload = false, m_Coverage = false, m_IncludeFixes = false;
    std::vector<std::string> m_EmitKinds;
    std::filesystem::path m_EmitDir;
    bool m_HumanFormat = false, m_HtmlFormat = false, m_DocCommand = false;
    bool m_LinkCpp = false;
    // L3 (D639): `--test` builds the test runner executable
    // (LoweringOptions::test).
    bool m_TestBuild = false;
    // VG (G1b): `--bench` builds the bench runner executable
    // (LoweringOptions::bench).
    bool m_BenchBuild = false;
    bool m_BackendFlagSet = false;
    std::optional<bool> m_DevSharedDepsFlag;
    std::optional<bool> m_UnsafeChecksFlag;
    bool m_Verbose = false;
    bool m_ExplainCache = false;
    bool m_TargetExplicit = false;
    std::string m_Command, m_Target, m_TargetSdk, m_Runner;
    std::filesystem::path m_Input, m_Output, m_TimingsPath, m_EmitDepsPath, m_ModuleRoot, m_SourcePlanPath, m_DocOut,
        m_StdRoot, m_LayoutPath;
    std::filesystem::path m_OptimizationReportPath;
    std::filesystem::path m_EmitAsmPath;
    std::filesystem::path m_EmitOptIrPath;
    std::filesystem::path m_PgoGenerateDir;
    std::filesystem::path m_PgoUsePath;
    bool m_ExplainInlining = false;
    bool m_ExplainVectorization = false;
    FileExport m_FileExport;
    std::filesystem::path m_CacheRoot = std::filesystem::path(".agni") / "compiler";
    // -j: codegen worker threads (D37); 0 = default_workers (one per hardware
    // thread).
    std::size_t m_Jobs = 0;
    DiagnosticVersion m_Version = DiagnosticVersion::V11;
    LanguageMode m_LanguageMode = k_DefaultLanguageMode;
    LoweringOptions::Debug m_DebugLevel = LoweringOptions::Debug::None;
    // H1.5: `--sanitize=` set (empty = off); slice 5d: `--fuzz-target=` (fuzzer
    // sets only).
    std::string m_Sanitize, m_FuzzTarget;
    // RF2.a1 (history.md#library-output): `--lib shared|static`; empty =
    // executable.
    std::string m_LibraryKind;
    // RF2.b1: `--emit-header PATH` (with --lib): the C header of the exports.
    std::filesystem::path m_HeaderPath;
    // R6a.8: `--link-lib=NAME` system libraries, in first-use order.
    std::vector<std::string> m_LinkLibraries;
    // CR-054: `--link-dir=DIR` absolute library search directories, in precedence order.
    std::vector<std::string> m_LinkLibraryDirs;
    // VG G3a/G3b: `--link-archive=PATH` static archives and `--link-cpp`.
    std::vector<std::string> m_LinkArchives;
    // P2 b8 kill switch: `--no-incremental` / AGNI_NO_INCREMENTAL=1 reads no
    // cache (input-manifest no-op, module summaries, CGU manifest), so every CGU
    // is built and linked as a clean build would; the records are still written.
    bool m_NoIncremental;
    // H2.4a (D581): `--unsafe-checks=on|off`; unset = on at O0, off at O2
    // (--release). P2 a6 (D-P2.35): `--opt-level=0|1|2|3`; unset = 2 with
    // --release, else 0. The level picks the code generator's recipe; --release
    // keeps picking the profile (unsafe-checks default, source-plan chain,
    // @build::profile).
    int m_OptLevel = -1;
    // `--test-modules FILE`: root-package modules (one logical name per line) the
    // entry may never import, loaded anyway so their tests run.
    std::string m_TestModulesPath;
    // `--test-filter=SUBSTR`: compile and emit only matching root-package unit tests.
    std::string m_TestFilter;
    // `--shared-dep-pkg=PKGID`: non-root dependency packages eligible for `--dev-shared-deps`.
    std::vector<std::string> m_SharedDepPackages;
    std::string m_Lto;
    std::string m_Backend;
    // R6a-5: `--deny-panic-from=SYM,..` / `--panic-allowlist=FILE`
    // (driver/panic_gate.h).
    PanicGateOptions m_PanicGate;
    // H5.3b: `--profile=NAME` (custom names inherit release with --release, else
    // dev) and
    // `--feature=NAME` (single-file builds: declares + enables, D-H5.12).
    std::string m_Profile;
    std::vector<std::string> m_Features;
    // `--declare-feature=NAME`: declared, off; any one makes undeclared names
    // E0804 (D-C303).
    std::vector<std::string> m_DeclaredFeatures;
    // H5.2: `--cpu=NAME` and `--target-feature=+a,-b` (repeatable, in order).
    std::string m_Cpu;
    std::vector<std::string> m_TargetFeatureChanges;
    std::vector<std::pair<std::string, std::string>> m_Remap;
    // `--progress=auto|always|never` (progress.hpp); empty = AGNI_PROGRESS, else
    // auto.
    std::string m_ProgressFlag;
    std::string m_ColorFlag;
    std::string m_DiagnosticStyleFlag;
    std::string m_PriorityFlag;

private:
    struct Argument;
    auto ValidateBuildOptions(Source& source) const -> bool;
    auto ValidateOutputs(Source& source) const -> bool;
    auto ParseReportOption(const Argument& option, Source& source, bool& versionSeen) -> bool;
    auto ParseInstrumentationOption(const std::string& arg, Source& source) -> bool;
    auto ParseLinkOption(const std::string& arg, Source& source) -> bool;
    auto ParseTargetOption(const Argument& option, Source& source) -> bool;
    auto ParseBackendOption(const std::string& arg, Source& source) -> bool;
    auto ParseOutputOption(const Argument& option, Source& source) -> bool;
    auto ParsePathOption(const Argument& option, Source& source) -> bool;
    auto ParseLimitOption(const Argument& option, Source& source) -> bool;
    auto ParseConsoleOption(const std::string& arg, Source& source) -> bool;
    void ReadDiagnosticPreferences(int argc, char* const* argv);
};
} // namespace Agni
