#include "driver/FileRequest.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <filesystem>
#include <set>
#include <string>
#include <system_error>
#include <string_view>
#include <utility>

#include "base/concurrency/WorkerLimits.hpp"
#include "DiagnosticRender.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "diagnostics/Recovery.hpp"
#include "driver/FileExport.hpp"
#include "lowering/api/Options.hpp"
#include "NativeTools.hpp"
#include "Noop.hpp"
#include "platform/Environment.hpp"
#include "platform/Files.hpp"
#include "platform/ProcessTuning.hpp"
#include "Progress.hpp"
#include "source/SourceFile.hpp"
#include "source/SourceLimits.hpp"
#include "support/count/ParseCount.hpp"
#include "support/ToolName.hpp"
#include "Target.hpp"

namespace Agni
{
namespace Fs = std::filesystem;

FileRequest::FileRequest(int argc, char* const* argv, const FileExporter& exporter)
    : m_Command(argc > 1 ? argv[1] : "help"),
      m_Target(ResolveDefaultTarget(NativeTools::BundledDefaultProfile()).m_Name), m_FileExport{exporter, {}, {}},
      m_NoIncremental(IncrementalDisabledByEnvironment()), m_Backend(BackendFromEnvironment())
{
}

void FileRequest::ReadDiagnosticPreferences(int argc, char* const* argv)
{
    // Detect JSON/color/style preferences even if an earlier argument is invalid.
    for (int i = 2; i < argc; ++i)
    {
        const std::string_view k_Opt(argv[i]);
        if ((k_Opt == "--format" && i + 1 < argc && std::string_view(argv[i + 1]) == "json") ||
            (m_Command == "capabilities" && k_Opt == "--json"))
        {
            m_Json = true;
        }
        else if (k_Opt == "--diagnostics-version" && i + 1 < argc)
        {
            m_Version = ParseDiagnosticVersion(argv[i + 1]).value_or(DiagnosticVersion::V11);
        }
        else if (k_Opt.starts_with("--color=") && ValidColorValue(k_Opt.substr(8)))
        {
            m_ColorFlag = std::string(k_Opt.substr(8));
        }
        else if (k_Opt.starts_with("--diagnostic-style=") && ValidDiagnosticStyle(k_Opt.substr(19)))
        {
            m_DiagnosticStyleFlag = std::string(k_Opt.substr(19));
        }
    }
    SetDiagnosticColor(ResolveColor(m_ColorFlag, m_Json));
    SetDiagnosticStyle(ResolveDiagnosticStyle(m_DiagnosticStyleFlag, m_ColorFlag, m_Json));
}

namespace
{
constexpr std::array<std::string_view, 3> k_ValidLtoModes = {"off", "full", "thin"};

auto IsValidLtoMode(std::string_view mode) -> bool
{
    return std::find(k_ValidLtoModes.begin(), k_ValidLtoModes.end(), mode) != k_ValidLtoModes.end();
}

auto LtoModeChoices() -> std::string
{
    std::string result;
    const std::size_t k_Count = k_ValidLtoModes.size();
    for (std::size_t i = 0; i < k_Count; ++i)
    {
        if (i > 0)
        {
            result += (i + 1 == k_Count) ? " or " : ", ";
        }
        result += k_ValidLtoModes[i];
    }
    return result;
}

auto RecordRequestFailure(Source& source, std::string code, std::string message) -> bool
{
    RecordFailure(source, Diagnostic{std::move(code), std::move(message), {0, 0}, source.Locate({0, 0})});
    return false;
}
} // namespace

// The option owns its spelling. Only Value advances the cursor to a second
// token. A handler returning false must leave both cursor and request intact.
struct FileRequest::Argument
{
    std::string m_Spelling;
    int& m_Index;
    int m_Count;
    char* const* m_Args;

    auto Value(Source& source) const -> std::optional<std::string>
    {
        if (m_Index + 1 >= m_Count)
        {
            RecordRequestFailure(source, "E0005", "missing value after " + m_Spelling);
            return std::nullopt;
        }
        return std::string(m_Args[++m_Index]);
    }
};

auto FileRequest::ParseReportOption(const Argument& option, Source& source, bool& versionSeen) -> bool
{
    const auto& arg = option.m_Spelling;
    if (arg == "--format")
    {
        auto fOpt = option.Value(source);
        if (!fOpt)
        {
            return false;
        }
        const auto& f = *fOpt;
        if (m_Command == "capabilities" && f != "json" && f != "human")
        {
            return RecordRequestFailure(source, "E0005", "capabilities format must be json or human");
        }
        if (f != "json" && f != "human" && f != "html")
        {
            return RecordRequestFailure(source, "E0005", "format must be json, human or html");
        }
        m_Json = f == "json";
        m_HtmlFormat = f == "html";
        m_HumanFormat = f == "human";
    }
    else if (arg == "--diagnostics-version")
    {
        const auto k_Value = option.Value(source);
        if (!k_Value)
        {
            return false;
        }
        const auto k_Requested = ParseDiagnosticVersion(*k_Value);
        if (!k_Requested || versionSeen)
        {
            return RecordRequestFailure(source, "E0005", "specify --diagnostics-version once with 1.1 or 1.2");
        }
        versionSeen = true;
        m_Version = *k_Requested;
    }
    else if (arg == "--language" || arg.starts_with("--language="))
    {
        const auto k_Value = arg == "--language" ? option.Value(source) : std::optional<std::string>(arg.substr(11));
        if (!k_Value)
        {
            return false;
        }
        const auto k_Mode = ParseLanguageMode(*k_Value);
        if (!k_Mode)
        {
            return RecordRequestFailure(source, "E0005", "--language must be \"legacy\" or \"2026\"");
        }
        m_LanguageMode = *k_Mode;
    }
    else if (arg == "--out")
    {
        const auto k_Value = option.Value(source);
        if (!k_Value)
        {
            return false;
        }
        m_DocOut = *k_Value;
    }
    else if (arg == "--release")
    {
        m_Release = true;
    }
    else if (arg == "--doc-check")
    {
        m_DocCheck = true;
    }
    else if (arg == "--check-conventions")
    {
        m_CheckConventions = true;
    }
    else if (arg == "--strict-build")
    {
        m_StrictBuild = m_LintCheck = true;
    }
    else if (arg == "--lint")
    {
        m_LintCheck = true;
    }
    else if (arg == "--deny-warnings")
    {
        m_DenyWarnings = true;
    }
    else if (arg == "--trace-resources")
    {
        m_TraceResources = true;
    }
    else if (arg == "--error-traces")
    {
        m_ErrorTraces = true;
    }
    else if (arg == "--emit-llvm")
    {
        m_EmitLlvm = true;
    }
    else if (arg == "--emit-obj")
    {
        m_EmitObj = true;
    }
    else if (arg == "--emit" || arg.starts_with("--emit="))
    {
        const auto k_Value = arg == "--emit" ? option.Value(source) : std::optional<std::string>(arg.substr(7));
        if (!k_Value)
        {
            return false;
        }
        if (k_Value->empty())
        {
            return RecordRequestFailure(source, "E0005",
                                        "--emit requires one or more of mir, llvm-ir, asm, obj, dylib");
        }
        std::size_t pos = 0;
        while (pos <= k_Value->size())
        {
            const std::size_t k_Comma = std::min(k_Value->find(',', pos), k_Value->size());
            const std::string k_Part = k_Value->substr(pos, k_Comma - pos);
            if (k_Part != "mir" && k_Part != "llvm-ir" && k_Part != "asm" && k_Part != "obj" && k_Part != "dylib")
            {
                return RecordRequestFailure(source, "E0005",
                                            "unknown --emit kind '" + k_Part +
                                                "' (expected mir, llvm-ir, asm, obj, or dylib)");
            }
            if (!HasEmitKind(k_Part))
            {
                m_EmitKinds.push_back(k_Part);
            }
            if (k_Comma == k_Value->size())
            {
                break;
            }
            pos = k_Comma + 1;
        }
    }
    else if (arg == "--emit-dir" || arg.starts_with("--emit-dir="))
    {
        const auto k_Value = arg == "--emit-dir" ? option.Value(source) : std::optional<std::string>(arg.substr(11));
        if (!k_Value)
        {
            return false;
        }
        if (k_Value->empty())
        {
            return RecordRequestFailure(source, "E0005", "--emit-dir requires a directory path");
        }
        m_EmitDir = *k_Value;
    }
    else if (arg == "--emit-stdout")
    {
        m_EmitStdout = true;
    }
    else if (arg == "--hot-reload")
    {
        m_HotReload = true;
    }
    else if (arg == "--coverage")
    {
        m_Coverage = true;
    }
    else if (arg == "--include-fixes")
    {
        m_IncludeFixes = true;
    }
    else if (arg == "--explain-inlining")
    {
        m_ExplainInlining = true;
    }
    else if (arg == "--explain-vectorization")
    {
        m_ExplainVectorization = true;
    }
    else
    {
        return false;
    }
    return true;
}

auto FileRequest::ParseInstrumentationOption(const std::string& arg, Source& source) -> bool
{
    if (arg.starts_with("--debug="))
    {
        // H1.1 internal flag (D294): not in help until H1.3 adds the manifest
        // setting.
        const auto k_Level = arg.substr(8);
        if (k_Level == "none")
        {
            m_DebugLevel = LoweringOptions::Debug::None;
        }
        else if (k_Level == "lines")
        {
            m_DebugLevel = LoweringOptions::Debug::Lines;
        }
        else if (k_Level == "full")
        {
            m_DebugLevel = LoweringOptions::Debug::Full;
        }
        else
        {
            return RecordRequestFailure(source, "E0005", "--debug must be none, lines or full");
        }
    }
    else if (arg.starts_with("--sanitize="))
    {
        // H1.5 (D508): the set names; which ones build is checked per target
        // below.
        const auto k_Set = SanitizerSet(std::string_view(arg).substr(11));
        if (!k_Set)
        {
            return RecordRequestFailure(source, "E0005", "--sanitize must be " + SanitizerChoices(false, false));
        }
        m_Sanitize = *k_Set;
    }
    else
    {
        return false;
    }
    return true;
}

auto FileRequest::ParseLinkOption(const std::string& arg, Source& source) -> bool
{
    if (arg.starts_with("--link-lib="))
    {
        // R6a.8 (D988): a bare system library name (never a flag or path);
        // repeats collapse, at most max_link_libraries.
        const auto k_Library = arg.substr(11);
        if (!ValidLinkLibrary(k_Library))
        {
            return RecordRequestFailure(source, "E0005",
                                        "--link-lib takes a bare library name: ASCII letters, digits, '_', "
                                        "'.', '+' or '-', not starting with '-' or '.'");
        }
        if (std::find(m_LinkLibraries.begin(), m_LinkLibraries.end(), k_Library) == m_LinkLibraries.end())
        {
            m_LinkLibraries.push_back(k_Library);
        }
        if (m_LinkLibraries.size() > k_MaxLinkLibraries)
        {
            return RecordRequestFailure(source, "E0005",
                                        "at most " + std::to_string(k_MaxLinkLibraries) + " --link-lib");
        }
    }
    else if (arg.starts_with("--link-dir="))
    {
        const auto k_Dir = arg.substr(11);
#ifdef _WIN32
        const bool k_OptionLike = k_Dir.starts_with('/');
#else
        constexpr bool k_OptionLike = false;
#endif
        if (k_Dir.empty() || k_OptionLike || !Fs::path(k_Dir).is_absolute())
        {
            return RecordRequestFailure(source, "E0005", "--link-dir requires an absolute directory path");
        }
        if (std::find(m_LinkLibraryDirs.begin(), m_LinkLibraryDirs.end(), k_Dir) == m_LinkLibraryDirs.end())
        {
            m_LinkLibraryDirs.push_back(k_Dir);
        }
        if (m_LinkLibraryDirs.size() > k_MaxLinkLibraries)
        {
            return RecordRequestFailure(source, "E0005",
                                        "at most " + std::to_string(k_MaxLinkLibraries) + " --link-dir entries");
        }
    }
    else if (arg.starts_with("--link-archive="))
    {
        const auto k_Archive = arg.substr(15);
        // CI.2: an absolute path only (the driver passes canonical ones), so the
        // linker does not read it as an option (`-x`) or a response file (`@x`).
        // Windows accepts `//server/share`, but lld-link can read a leading
        // slash as an option. The Windows driver passes `\\server\share`.
        // Cross-host COFF linking relies on lld-link's POSIX path fallback.
#ifdef _WIN32
        const bool k_OptionLike = k_Archive.starts_with('/');
#else
        constexpr bool k_OptionLike = false;
#endif
        if (k_Archive.empty() || k_OptionLike || !Fs::path(k_Archive).is_absolute())
        {
            return RecordRequestFailure(source, "E0005", "--link-archive requires an absolute file path");
        }
        if (std::find(m_LinkArchives.begin(), m_LinkArchives.end(), k_Archive) == m_LinkArchives.end())
        {
            m_LinkArchives.push_back(k_Archive);
        }
        if (m_LinkArchives.size() > k_MaxLinkArchives)
        {
            return RecordRequestFailure(source, "E0005",
                                        "at most " + std::to_string(k_MaxLinkArchives) + " --link-archive entries");
        }
    }
    else if (arg == "--link-cpp")
    {
        m_LinkCpp = true;
    }
    else
    {
        return false;
    }
    return true;
}

auto FileRequest::ParseTargetOption(const Argument& option, Source& source) -> bool
{
    const auto& arg = option.m_Spelling;
    if (arg == "--target-sdk" || arg.starts_with("--target-sdk="))
    {
        const auto k_Value = arg == "--target-sdk" ? option.Value(source) : std::optional<std::string>(arg.substr(13));
        if (!k_Value)
        {
            return false;
        }
        if (k_Value->empty())
        {
            return RecordRequestFailure(source, "E0005", "--target-sdk requires a directory path");
        }
        m_TargetSdk = *k_Value;
    }
    else if (arg == "--runner" || arg.starts_with("--runner="))
    {
        const auto k_Value = arg == "--runner" ? option.Value(source) : std::optional<std::string>(arg.substr(9));
        if (!k_Value)
        {
            return false;
        }
        if (*k_Value != "qemu-user")
        {
            return RecordRequestFailure(source, "E0005", "--runner must be qemu-user");
        }
        m_Runner = *k_Value;
    }
    else if (arg.starts_with("--cpu="))
    {
        m_Cpu = arg.substr(6);
    }
    else if (arg.starts_with("--target-feature="))
    {
        for (size_t at = 17; at <= arg.size();)
        {
            const auto k_Comma = std::min(arg.find(',', at), arg.size());
            m_TargetFeatureChanges.push_back(arg.substr(at, k_Comma - at));
            at = k_Comma + 1;
            if (m_TargetFeatureChanges.size() > k_MaxTargetFeatureChanges)
            {
                break; // reported by target_config_error
            }
        }
    }
    else if (arg.starts_with("--profile="))
    {
        m_Profile = arg.substr(10);
        if (!ValidBuildName(m_Profile))
        {
            return RecordRequestFailure(source, "E0005",
                                        "--profile takes a name of 1 to 64 lowercase ASCII letters, "
                                        "digits, '_' or '-'");
        }
    }
    else if (arg.starts_with("--feature=") || arg.starts_with("--declare-feature="))
    {
        const bool k_Enable = arg.starts_with("--feature=");
        auto& list = k_Enable ? m_Features : m_DeclaredFeatures;
        auto feature = arg.substr(k_Enable ? 10 : 18);
        if (!ValidBuildName(feature))
        {
            return RecordRequestFailure(source, "E0005",
                                        "--feature takes a name of 1 to 64 lowercase ASCII letters, "
                                        "digits, '_' or '-'");
        }
        if (std::find(list.begin(), list.end(), feature) == list.end())
        {
            list.push_back(std::move(feature));
        }
        if (list.size() > k_MaxBuildFeatures)
        {
            return RecordRequestFailure(source, "E0005",
                                        "at most " + std::to_string(k_MaxBuildFeatures) + " --feature");
        }
    }
    else
    {
        return false;
    }
    return true;
}

auto FileRequest::ParseBackendOption(const std::string& arg, Source& source) -> bool
{
    if (arg.starts_with("--opt-level="))
    {
        const auto k_Level = arg.substr(12);
        if (k_Level != "0" && k_Level != "1" && k_Level != "2" && k_Level != "3")
        {
            return RecordRequestFailure(source, "E0005", "--opt-level must be 0, 1, 2 or 3");
        }
        m_OptLevel = k_Level[0] - '0';
    }
    else if (arg.starts_with("--lto="))
    {
        m_Lto = arg.substr(6);
        if (!IsValidLtoMode(m_Lto))
        {
            return RecordRequestFailure(source, "E0005", "--lto must be " + LtoModeChoices());
        }
    }
    else if (arg.starts_with("--backend="))
    {
        m_Backend = arg.substr(10);
        m_BackendFlagSet = true;
        if (m_Backend != "auto" && m_Backend != "fast" && m_Backend != "llvm")
        {
            return RecordRequestFailure(source, "E0005", "--backend must be auto, fast or llvm");
        }
    }
    else if (arg.starts_with("--unsafe-checks="))
    {
        const auto k_Setting = arg.substr(16);
        if (k_Setting != "on" && k_Setting != "off")
        {
            return RecordRequestFailure(source, "E0005", "--unsafe-checks must be on or off");
        }
        m_UnsafeChecksFlag = k_Setting == "on";
    }
    else if (arg.starts_with("--deny-panic-from="))
    {
        auto& entries = m_PanicGate.m_Entries;
        for (size_t at = 18; at <= arg.size();)
        {
            const auto k_Comma = std::min(arg.find(',', at), arg.size());
            auto entry = arg.substr(at, k_Comma - at);
            at = k_Comma + 1;
            if (entry.empty())
            {
                return RecordRequestFailure(source, "E0005", "--deny-panic-from takes `export C fn` symbols");
            }
            if (std::find(entries.begin(), entries.end(), entry) == entries.end())
            {
                entries.push_back(std::move(entry));
            }
        }
    }
    else if (arg.starts_with("--panic-allowlist="))
    {
        m_PanicGate.m_AllowlistPath = arg.substr(18);
        if (m_PanicGate.m_AllowlistPath.empty())
        {
            return RecordRequestFailure(source, "E0005", "--panic-allowlist takes a file");
        }
    }
    else if (arg.starts_with("--fuzz-target="))
    {
        m_FuzzTarget = arg.substr(14);
        if (m_FuzzTarget.empty())
        {
            return RecordRequestFailure(source, "E0005", "--fuzz-target takes a function name");
        }
    }
    else if (arg.starts_with("--remap-path-prefix="))
    {
        const auto k_Pair = arg.substr(20);
        const auto k_Split = k_Pair.find('=');
        if (k_Split == std::string::npos || k_Split == 0)
        {
            return RecordRequestFailure(source, "E0005", "--remap-path-prefix takes FROM=TO");
        }
        m_Remap.emplace_back(k_Pair.substr(0, k_Split), k_Pair.substr(k_Split + 1));
    }
    else
    {
        return false;
    }
    return true;
}

auto FileRequest::ParseOutputOption(const Argument& option, Source& source) -> bool
{
    const auto& arg = option.m_Spelling;
    if (arg == "--lib")
    {
        const auto k_Value = option.Value(source);
        if (!k_Value)
        {
            return false;
        }
        m_LibraryKind = *k_Value;
        if (m_LibraryKind != "shared" && m_LibraryKind != "static" && m_LibraryKind != "reloadable")
        {
            return RecordRequestFailure(source, "E0005", "--lib takes shared, static, or reloadable");
        }
    }
    else if (arg == "--emit-header")
    {
        const auto k_Value = option.Value(source);
        if (!k_Value)
        {
            return false;
        }
        const Fs::path k_Raw = *k_Value;
        std::error_code ec;
        const auto k_Abs = Fs::absolute(k_Raw, ec);
        m_HeaderPath = (ec ? k_Raw : k_Abs).lexically_normal();
    }
    else if (arg == "--test")
    {
        m_TestBuild = true;
    }
    else if (arg == "--bench")
    {
        m_BenchBuild = true;
    }
    else if (arg == "--test-filter" || arg.starts_with("--test-filter="))
    {
        if (arg.starts_with("--test-filter="))
        {
            m_TestFilter = arg.substr(14);
        }
        else
        {
            const auto k_Value = option.Value(source);
            if (!k_Value)
            {
                return false;
            }
            m_TestFilter = *k_Value;
        }
    }
    else if (arg == "--shared-dep-pkg" || arg.starts_with("--shared-dep-pkg="))
    {
        std::string pkgId;
        if (arg.starts_with("--shared-dep-pkg="))
        {
            pkgId = arg.substr(17);
        }
        else
        {
            const auto k_Value = option.Value(source);
            if (!k_Value)
            {
                return false;
            }
            pkgId = *k_Value;
        }
        if (!pkgId.empty() &&
            std::find(m_SharedDepPackages.begin(), m_SharedDepPackages.end(), pkgId) == m_SharedDepPackages.end())
        {
            m_SharedDepPackages.push_back(std::move(pkgId));
        }
    }
    else if (arg == "--no-incremental")
    {
        m_NoIncremental = true;
    }
    else if (arg == "--verify-incremental")
    {
        // main() takes it off a build's arguments (verify_incremental.hpp).
        return RecordRequestFailure(source, "E0005", "--verify-incremental works with build only");
    }
    else
    {
        return false;
    }
    return true;
}

auto FileRequest::ParsePathOption(const Argument& option, Source& source) -> bool
{
    const auto& arg = option.m_Spelling;
    if (arg == "--test-modules")
    {
        const auto k_Value = option.Value(source);
        if (!k_Value)
        {
            return false;
        }
        m_TestModulesPath = *k_Value;
    }
    else if (arg == "-o" || arg == "--output")
    {
        const auto k_Value = option.Value(source);
        if (!k_Value)
        {
            return false;
        }
        m_Output = Utf8ToPath(*k_Value);
    }
    else if (arg == "--timings")
    {
        const auto k_Value = option.Value(source);
        if (!k_Value)
        {
            return false;
        }
        m_TimingsPath = *k_Value;
    }
    else if (arg == "--emit-deps")
    {
        const auto k_Value = option.Value(source);
        if (!k_Value)
        {
            return false;
        }
        m_EmitDepsPath = *k_Value;
    }
    else if (arg.starts_with("--emit-deps="))
    {
        m_EmitDepsPath = arg.substr(12);
        if (m_EmitDepsPath.empty())
        {
            return RecordRequestFailure(source, "E0005", "missing value after --emit-deps=");
        }
    }
    else if (arg == "--optimization-report")
    {
        const auto k_Value = option.Value(source);
        if (!k_Value)
        {
            return false;
        }
        if (k_Value->empty())
        {
            return RecordRequestFailure(source, "E0005", "missing value after --optimization-report");
        }
        m_OptimizationReportPath = *k_Value;
    }
    else if (arg.starts_with("--optimization-report="))
    {
        m_OptimizationReportPath = arg.substr(22);
        if (m_OptimizationReportPath.empty())
        {
            return RecordRequestFailure(source, "E0005", "missing value after --optimization-report=");
        }
    }
    else if (arg == "--emit-asm")
    {
        const auto k_Value = option.Value(source);
        if (!k_Value)
        {
            return false;
        }
        if (k_Value->empty())
        {
            return RecordRequestFailure(source, "E0005", "missing value after --emit-asm");
        }
        m_EmitAsmPath = *k_Value;
    }
    else if (arg.starts_with("--emit-asm="))
    {
        m_EmitAsmPath = arg.substr(11);
        if (m_EmitAsmPath.empty())
        {
            return RecordRequestFailure(source, "E0005", "missing value after --emit-asm=");
        }
    }
    else if (arg == "--pgo-generate")
    {
        const auto k_Value = option.Value(source);
        if (!k_Value)
        {
            return false;
        }
        if (k_Value->empty())
        {
            return RecordRequestFailure(source, "E0005", "missing value after --pgo-generate");
        }
        m_PgoGenerateDir = *k_Value;
    }
    else if (arg.starts_with("--pgo-generate="))
    {
        const auto k_Value = arg.substr(15);
        if (k_Value.empty())
        {
            return RecordRequestFailure(source, "E0005", "missing value after --pgo-generate=");
        }
        m_PgoGenerateDir = k_Value;
    }
    else if (arg == "--pgo-use")
    {
        const auto k_Value = option.Value(source);
        if (!k_Value)
        {
            return false;
        }
        if (k_Value->empty())
        {
            return RecordRequestFailure(source, "E0005", "missing value after --pgo-use");
        }
        m_PgoUsePath = *k_Value;
    }
    else if (arg.starts_with("--pgo-use="))
    {
        const auto k_Value = arg.substr(10);
        if (k_Value.empty())
        {
            return RecordRequestFailure(source, "E0005", "missing value after --pgo-use=");
        }
        m_PgoUsePath = k_Value;
    }
    else if (auto* path = m_FileExport.Destination(arg))
    {
        if (!path->empty())
        {
            return RecordRequestFailure(source, "E0005", arg + " requires exactly one path");
        }
        const auto k_Value = option.Value(source);
        if (!k_Value)
        {
            return false;
        }
        *path = *k_Value;
        if (path->empty())
        {
            return RecordRequestFailure(source, "E0005", arg + " requires exactly one path");
        }
    }
    else if (arg == "--emit-layout")
    {
        const auto k_Value = option.Value(source);
        if (!k_Value)
        {
            return false;
        }
        m_LayoutPath = *k_Value; // H3.1b3 (D703): layout oracle input (D-C54)
    }
    else if (arg == "--module-root")
    {
        const auto k_Value = option.Value(source);
        if (!k_Value)
        {
            return false;
        }
        m_ModuleRoot = *k_Value;
    }
    else if (arg == "--std-root")
    {
        const auto k_Value = option.Value(source);
        if (!k_Value)
        {
            return false;
        }
        m_StdRoot = *k_Value;
    }
    else if (arg == "--source-plan")
    {
        const auto k_Value = option.Value(source);
        if (!k_Value)
        {
            return false;
        }
        m_SourcePlanPath = *k_Value;
    }
    else if (arg == "--cache-root")
    {
        const auto k_Value = option.Value(source);
        if (!k_Value)
        {
            return false;
        }
        m_CacheRoot = Utf8ToPath(*k_Value);
    }
    else if (arg == "--target")
    {
        const auto k_Value = option.Value(source);
        if (!k_Value)
        {
            return false;
        }
        m_Target = *k_Value;
        m_TargetExplicit = true;
    }
    else
    {
        return false;
    }
    return true;
}

auto FileRequest::ParseLimitOption(const Argument& option, Source& source) -> bool
{
    const auto& arg = option.m_Spelling;
    if (arg == "--error-limit")
    {
        const auto k_Value = option.Value(source);
        if (!k_Value)
        {
            return false;
        }
        const auto k_Limit = Agni::ParseCount(*k_Value);
        if (!k_Limit)
        {
            return RecordRequestFailure(source, "E0005", "--error-limit takes a decimal count (0 = unlimited)");
        }
        SetErrorLimit(*k_Limit);
    }
    else if (arg == "--borrow-work-scale")
    {
        const auto k_Value = option.Value(source);
        if (!k_Value)
        {
            return false;
        }
        const auto k_Scale = Agni::ParseCount(*k_Value);
        if (!k_Scale)
        {
            return RecordRequestFailure(source, "E0005",
                                        "--borrow-work-scale takes a decimal multiplier (0 = unlimited)");
        }
        SetBorrowWorkScale(*k_Scale);
    }
    else if (arg == "-j")
    {
        const auto k_Value = option.Value(source);
        if (!k_Value)
        {
            return false;
        }
        const auto k_Count = Agni::ParseCount(*k_Value);
        if (!k_Count || *k_Count == 0)
        {
            return RecordRequestFailure(source, "E0005", "-j takes a positive decimal thread count");
        }
        m_Jobs = *k_Count;
        SetFrontendJobs(m_Jobs); // P2 b3: the loader's prefetch too
    }
    else
    {
        return false;
    }
    return true;
}

auto FileRequest::ParseConsoleOption(const std::string& arg, Source& source) -> bool
{
    if (arg.starts_with("--progress="))
    {
        m_ProgressFlag = arg.substr(11);
        if (!Progress::ValidValue(m_ProgressFlag))
        {
            return RecordRequestFailure(source, "E0005", "--progress takes auto, always or never");
        }
    }
    else if (arg.starts_with("--color="))
    {
        m_ColorFlag = arg.substr(8);
        if (!ValidColorValue(m_ColorFlag))
        {
            return RecordRequestFailure(source, "E0005", "--color takes auto, always or never");
        }
    }
    else if (arg.starts_with("--diagnostic-style="))
    {
        m_DiagnosticStyleFlag = arg.substr(19);
        if (!ValidDiagnosticStyle(m_DiagnosticStyleFlag))
        {
            return RecordRequestFailure(source, "E0005", "--diagnostic-style takes auto, short, plain or rich");
        }
    }
    else if (arg.starts_with("--priority="))
    {
        m_PriorityFlag = arg.substr(11);
        if (!ValidProcessPriority(m_PriorityFlag))
        {
            return RecordRequestFailure(source, "E0005", "--priority takes below-normal, normal or high");
        }
    }
    else if (arg == "-v" || arg == "--verbose")
    {
        m_Verbose = true;
    }
    else if (arg == "--explain-cache")
    {
        m_ExplainCache = true;
    }
    else if (arg == "--daemon" || arg == "--no-daemon")
    {
        // Handled in main() before run_compiler; accepted here for
        // fallback/bypass paths.
    }
    else if (arg == "--dev-shared-deps")
    {
        m_DevSharedDepsFlag = true;
    }
    else if (arg == "--no-dev-shared-deps")
    {
        m_DevSharedDepsFlag = false;
    }
    else
    {
        return false;
    }
    return true;
}

auto FileRequest::ParseOptions(int argc, char* const* argv, Source& source) -> bool
{
    ReadDiagnosticPreferences(argc, argv);
    bool versionSeen = false;
    static const std::set<std::string> k_KnownCommands = {"help",  "--help", "-h",  "--version", "capabilities",
                                                          "check", "build",  "run", "doc"};
    if (!k_KnownCommands.contains(m_Command))
    {
        return RecordRequestFailure(source, "E0901",
                                    "command '" + m_Command + "' is not implemented; use capabilities");
    }
    for (int i = 2; i < argc; ++i)
    {
        const Argument k_Option{argv[i], i, argc, argv};
        const auto& arg = k_Option.m_Spelling;
        if (m_Command == "capabilities" && arg == "--json")
        {
            m_Json = true;
            continue;
        }
        if (m_Command == "capabilities" && arg.starts_with('-') && arg != "--format" && arg != "--target" &&
            arg != "--target-sdk" && !arg.starts_with("--target-sdk=") && arg != "--daemon" && arg != "--no-daemon" &&
            !arg.starts_with("--color=") && !arg.starts_with("--diagnostic-style="))
        {
            return RecordRequestFailure(source, "E0005", "unknown capabilities option '" + arg + "'");
        }
        const bool k_Matched = ParseReportOption(k_Option, source, versionSeen) ||
                               ParseInstrumentationOption(arg, source) || ParseLinkOption(arg, source) ||
                               ParseTargetOption(k_Option, source) || ParseBackendOption(arg, source) ||
                               ParseOutputOption(k_Option, source) || ParsePathOption(k_Option, source) ||
                               ParseLimitOption(k_Option, source) || ParseConsoleOption(arg, source);
        if (!source.m_Diagnostics.empty())
        {
            return false;
        }
        if (k_Matched)
        {
            continue;
        }
        if (arg.starts_with('-'))
        {
            return RecordRequestFailure(source, "E0005", "unknown option '" + arg + "'");
        }
        if (m_Input.empty())
        {
            m_Input = Utf8ToPath(arg);
        }
        else
        {
            return RecordRequestFailure(source, "E0005", "only one source input is supported");
        }
    }
    const auto k_ExportValid = m_FileExport.Validate(m_Command == "check" && !m_ModuleRoot.empty() &&
                                                     m_SourcePlanPath.empty() && m_TestModulesPath.empty());
    if (!k_ExportValid)
    {
        return RecordRequestFailure(source, "E0005", k_ExportValid.error());
    }
    if (*k_ExportValid)
    {
        // An export must validate the selector and reproduce every artifact on each
        // check.
        m_NoIncremental = true;
    }
    if (versionSeen && (!m_Json || (m_Command != "check" && m_Command != "build")))
    {
        return RecordRequestFailure(source, "E0005", "--diagnostics-version needs check or build with --format json");
    }
    if (m_Command == "build" || m_Command == "run")
    {
        if (m_OptimizationReportPath.empty())
        {
            if (const auto k_Env = TryEnvironmentValue("AGNI_INTERNAL_OPT_REPORT");
                k_Env && *k_Env && !(*k_Env)->empty())
            {
                m_OptimizationReportPath = **k_Env;
            }
        }
        if (m_EmitAsmPath.empty())
        {
            if (const auto k_Env = TryEnvironmentValue("AGNI_INTERNAL_EMIT_ASM"); k_Env && *k_Env && !(*k_Env)->empty())
            {
                m_EmitAsmPath = **k_Env;
            }
        }
        if (m_EmitOptIrPath.empty())
        {
            if (const auto k_Env = TryEnvironmentValue("AGNI_INTERNAL_EMIT_OPT_IR");
                k_Env && *k_Env && !(*k_Env)->empty())
            {
                m_EmitOptIrPath = **k_Env;
            }
        }
        if (!m_ExplainInlining)
        {
            const auto k_Env = TryEnvironmentValue("AGNI_INTERNAL_EXPLAIN_INLINING");
            m_ExplainInlining = k_Env && *k_Env && **k_Env == "1";
        }
        if (!m_ExplainVectorization)
        {
            const auto k_Env = TryEnvironmentValue("AGNI_INTERNAL_EXPLAIN_VECTORIZATION");
            m_ExplainVectorization = k_Env && *k_Env && **k_Env == "1";
        }
    }
    return true;
}

auto FileRequest::ValidateCompilation(Source& source) -> bool
{
    if (m_Command == "doc")
    {
        // `doc` = check + doc checks (always on, D309), then the doc JSON
        // (history.md#crux-doc "Model + JSON"). `--format` names the doc output;
        // diagnostics go to stderr as human text so stdout carries only the JSON
        // (D318).
        if (m_HumanFormat || !m_Output.empty())
        {
            return RecordRequestFailure(source, "E0005",
                                        "doc writes JSON (--format json, --out PATH) or a site (--format "
                                        "html --out DIR)");
        }
        if (m_HtmlFormat && m_DocOut.empty())
        {
            return RecordRequestFailure(source, "E0005", "--format html needs --out DIR");
        }
        m_DocCommand = m_DocCheck = true;
        m_Json = false;
        m_Command = "check";
    }
    else if (!m_DocOut.empty())
    {
        return RecordRequestFailure(source, "E0005",
                                    "--out is a doc option (" + std::string(k_ToolName) + " doc FILE --out PATH.json)");
    }
    else if (m_HtmlFormat)
    {
        return RecordRequestFailure(
            source, "E0005", "--format html is a doc option (" + std::string(k_ToolName) + " doc FILE --format html)");
    }
    if (m_Command != "check" && m_Command != "build" && m_Command != "run")
    {
        return RecordRequestFailure(source, "E0901",
                                    "command '" + m_Command + "' is not implemented; use capabilities");
    }
    if (m_DocCheck && m_Command != "check")
    {
        return RecordRequestFailure(
            source, "E0005", "--doc-check is a check option (" + std::string(k_ToolName) + " check FILE --doc-check)");
    }
    if (m_CheckConventions && m_Command != "check")
    {
        return RecordRequestFailure(source, "E0005",
                                    "--check-conventions is a doc/check option (" + std::string(k_ToolName) +
                                        " doc|check FILE --check-conventions)");
    }
    if (m_StrictBuild && (m_SourcePlanPath.empty() || (m_Command != "check" && m_Command != "build")))
    {
        return RecordRequestFailure(source, "E0005", "--strict-build requires a project build");
    }
    if (m_LintCheck && !m_StrictBuild && m_Command != "check")
    {
        return RecordRequestFailure(source, "E0005",
                                    "--lint is a check option (" + std::string(k_ToolName) + " check FILE --lint)");
    }
    if (m_DenyWarnings && m_Command != "check")
    {
        return RecordRequestFailure(source, "E0005",
                                    "--deny-warnings is a check option (" + std::string(k_ToolName) +
                                        " check FILE --deny-warnings)");
    }
    if (m_ExplainCache && m_Command != "check" && m_Command != "build" && m_Command != "run")
    {
        return RecordRequestFailure(source, "E0005", "--explain-cache is a check/build/run option");
    }
    return ValidateBuildOptions(source) && ValidateOutputs(source);
}

auto FileRequest::ValidateBuildOptions(Source& source) const -> bool
{
    const bool k_CheckWithEmit = m_Command == "check" && !m_EmitKinds.empty();
    if (m_Command == "check" && !k_CheckWithEmit && m_DebugLevel != LoweringOptions::Debug::None)
    {
        return RecordRequestFailure(source, "E0005", "--debug is a build option (check emits no code)");
    }
    if (m_Command == "check" && !k_CheckWithEmit && m_OptLevel >= 0)
    {
        return RecordRequestFailure(source, "E0005", "--opt-level is a build option (check emits no code)");
    }
    if (m_Command == "check" && !k_CheckWithEmit && !m_Lto.empty())
    {
        return RecordRequestFailure(source, "E0005", "--lto is a build option (check emits no code)");
    }
    if (!m_EmitKinds.empty() && m_Command != "build" && m_Command != "check")
    {
        return RecordRequestFailure(source, "E0005", "--emit is supported on build and check");
    }
    if ((!m_EmitDir.empty() || m_EmitStdout) && m_EmitKinds.empty())
    {
        return RecordRequestFailure(source, "E0005", "--emit-dir and --emit-stdout require --emit");
    }
    if (m_HotReload && m_Command != "build")
    {
        return RecordRequestFailure(source, "E0005", "--hot-reload is a build option");
    }
    if (m_Coverage && m_Command != "build" && m_Command != "run")
    {
        return RecordRequestFailure(source, "E0005", "--coverage is a build/run option");
    }
    if (m_IncludeFixes && m_Command != "check" && m_Command != "build")
    {
        return RecordRequestFailure(source, "E0005", "--include-fixes is a check/build option");
    }
    if (m_Command == "check" && m_BackendFlagSet)
    {
        return RecordRequestFailure(source, "E0005", "--backend is a build option (check emits no code)");
    }
    if (m_Command == "check" && m_DevSharedDepsFlag.has_value())
    {
        return RecordRequestFailure(source, "E0005", "--dev-shared-deps is a build option (check links nothing)");
    }
    if (m_Backend != "auto" && m_Backend != "fast" && m_Backend != "llvm")
    {
        return RecordRequestFailure(source, "E0005", "--backend / AGNI_BACKEND must be auto, fast or llvm");
    }
    if (m_Command == "check" && !m_Sanitize.empty())
    {
        return RecordRequestFailure(source, "E0005", "--sanitize is a build option (check emits no code)");
    }
    if (m_Command == "check" &&
        (!m_LinkLibraries.empty() || !m_LinkLibraryDirs.empty() || !m_LinkArchives.empty() || m_LinkCpp))
    {
        return RecordRequestFailure(source, "E0005",
                                    "--link-lib/--link-dir/--link-archive are build options (check links nothing)");
    }
    // H7.0b (D919): objects only, so the commands that link or run refuse it.
    if (m_EmitObj && m_Command != "build")
    {
        return RecordRequestFailure(source, "E0005", "--emit-obj is a build option (objects, no link or run)");
    }
    if (m_Command == "check" && !m_OptimizationReportPath.empty())
    {
        return RecordRequestFailure(source, "E0005", "--optimization-report is a build option (check emits no code)");
    }
    if (m_Command == "check" && !m_EmitAsmPath.empty())
    {
        return RecordRequestFailure(source, "E0005", "--emit-asm is a build option (check emits no code)");
    }
    if (m_Command == "check" && m_ExplainInlining)
    {
        return RecordRequestFailure(source, "E0005", "--explain-inlining is a build option (check emits no code)");
    }
    if (m_Command == "check" && m_ExplainVectorization)
    {
        return RecordRequestFailure(source, "E0005", "--explain-vectorization is a build option (check emits no code)");
    }
    if (m_TestBuild && m_BenchBuild)
    {
        return RecordRequestFailure(source, "E0005", "--test and --bench cannot be combined");
    }
    if (!m_TestFilter.empty() && !m_TestBuild)
    {
        return RecordRequestFailure(source, "E0005", "--test-filter requires --test");
    }
    const bool k_HasPgoGenerate = !m_PgoGenerateDir.empty();
    const bool k_HasPgoUse = !m_PgoUsePath.empty();
    if (k_HasPgoGenerate || k_HasPgoUse)
    {
        if (m_Command == "check")
        {
            return RecordRequestFailure(source, "E0005", "--pgo-generate and --pgo-use are build options");
        }
        if (k_HasPgoGenerate && k_HasPgoUse)
        {
            return RecordRequestFailure(source, "E0005", "--pgo-generate and --pgo-use cannot be used together");
        }
        if (m_EmitObj || !m_Sanitize.empty() || !m_FuzzTarget.empty() || m_Lto == "full" || m_Lto == "thin")
        {
            return RecordRequestFailure(source, "E0005",
                                        "PGO is not supported with --emit-obj, --sanitize, --fuzz-target, or --lto");
        }
        if (m_Backend == "fast")
        {
            return RecordRequestFailure(source, "E0005", "PGO requires the LLVM backend");
        }
        const int k_EffectiveOpt = m_OptLevel >= 0 ? m_OptLevel : ((m_Release || m_Profile == "release") ? 2 : 0);
        if (k_EffectiveOpt <= 0)
        {
            return RecordRequestFailure(source, "E0005", "PGO requires optimization (--release or --opt-level=1..3)");
        }
        const auto* pgoTarget = m_Target.empty() ? &HostTarget() : FindTarget(m_Target);
        if (!pgoTarget || !CanRunOnHost(*pgoTarget))
        {
            return RecordRequestFailure(source, "E0005", "PGO is supported for host native targets only");
        }
        if (k_HasPgoUse)
        {
            std::error_code ec;
            const bool k_Regular = Fs::is_regular_file(m_PgoUsePath, ec);
            if (ec || !k_Regular)
            {
                return RecordRequestFailure(source, "E0005",
                                            "--pgo-use profile file not found or empty: " + PathToUtf8(m_PgoUsePath));
            }
            if (Fs::file_size(m_PgoUsePath, ec) == 0 || ec)
            {
                return RecordRequestFailure(source, "E0005",
                                            "--pgo-use profile file not found or empty: " + PathToUtf8(m_PgoUsePath));
            }
        }
        if (k_HasPgoGenerate)
        {
            std::error_code ec;
            if (Fs::is_regular_file(m_PgoGenerateDir, ec) && !ec)
            {
                return RecordRequestFailure(source, "E0005", "--pgo-generate path must be a directory, not a file");
            }
        }
    }
    return true;
}

auto FileRequest::ValidateOutputs(Source& source) const -> bool
{
    // RF2.a1 (D-C379): a library is a build mode; nothing to run, no test / fuzz
    // entry.
    const bool k_Library = !m_LibraryKind.empty();
    if (k_Library && (m_Command != "build" || m_EmitObj || m_TestBuild || m_BenchBuild || !m_Sanitize.empty()))
    {
        return RecordRequestFailure(source, "E0005",
                                    "--lib is a build option and takes no --emit-obj, --test, --bench or "
                                    "--sanitize");
    }
    if (!m_HeaderPath.empty() && !k_Library)
    {
        return RecordRequestFailure(source, "E0005", "--emit-header needs --lib shared|static|reloadable");
    }
    const bool k_EffectiveRelease = m_Release || m_Profile == "release";
    if (m_LibraryKind == "reloadable" && k_EffectiveRelease)
    {
        return RecordRequestFailure(
            source, "E0005", "--lib reloadable is dev-only and cannot be used with --release or --profile=release");
    }
    if (m_EmitObj && (m_EmitLlvm || WantsOptInspection() || !m_Sanitize.empty() || m_TestBuild || m_BenchBuild))
    {
        return RecordRequestFailure(source, "E0005",
                                    "--emit-obj takes no --emit-llvm, optimization inspection, --sanitize, --test or "
                                    "--bench (objects only)");
    }
    if (m_Command == "run" && m_Json)
    {
        return RecordRequestFailure(source, "E0005",
                                    "run has process output; use build --format json followed by "
                                    "the executable");
    }
    if (!m_Runner.empty() && m_Command != "run")
    {
        return RecordRequestFailure(source, "E0005", "--runner is a run option");
    }
    if (m_Input.empty())
    {
        return RecordRequestFailure(
            source, "E0005", "provide an .agni source file; use " + std::string(k_ToolName) + " for manifest builds");
    }
    return true;
}

} // namespace Agni
