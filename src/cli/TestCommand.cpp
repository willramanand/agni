#include "cli/TestCommand.hpp"

#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <iostream>
#include <iterator>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include "base/concurrency/WorkerLimits.hpp"
#include "base/concurrency/WorkerPool.hpp"
#include "base/Hash.hpp"
#include "cli/CompilerTransport.hpp"
#include "cli/CoverageReport.hpp"
#include "cli/ProgramRun.hpp"
#include "cli/ProjectBuild.hpp"
#include "cli/ProjectOptions.hpp"
#include "cli/ProjectPlan.hpp"
#include "cli/ProjectReport.hpp"
#include "cli/Relay.hpp"
#include "cli/Runner.hpp"
#include "cli/SymbolizeSupport.hpp"
#include "cli/TargetDoctor.hpp"
#include "cli/TestBundle.hpp"
#include "cli/TestImpact.hpp"
#include "cli/TestInputs.hpp"
#include "cli/UnitTestRunner.hpp"
#include "config.hpp"
#include "Daemon.hpp"
#include "NativeTools.hpp"
#include "DiagnosticRender.hpp"
#include "driver/IdentityRecord.hpp"
#include "package/Features.hpp"
#include "platform/Environment.hpp"
#include "platform/Files.hpp"
#include "platform/Subprocess.hpp"
#include "Progress.hpp"
#include "support/count/ParseCount.hpp"
#include "support/json_escape/JsonEscape.hpp"
#include "support/ToolName.hpp"

namespace Agni::Cli
{
namespace
{
namespace Fs = std::filesystem;
namespace Cp = Agni::Project;
struct IntegrationOutcome
{
    bool m_Completed = false;
    CompileResult m_Result;
    std::optional<Cp::Error> m_Error;
    std::string m_RelPath;
};

void PrintProgramOutcome(const ProjectReport& report, const IntegrationOutcome& outcome)
{
    const auto& res = outcome.m_Result;
    const Agni::Progress::Hold k_Hold;
    if (res.m_Compiler)
    {
        if (!report.m_Quiet || res.m_ExitCode != 0)
        {
            Agni::Cli::Relay(std::cout, res.m_Compiler->m_Out);
        }
        Agni::Cli::Relay(std::cerr, res.m_Compiler->m_Err);
    }
    if (res.m_Program)
    {
        Agni::Cli::Relay(std::cout, res.m_Program->m_Out);
        Agni::Cli::Relay(std::cerr, res.m_Program->m_Err);
    }
    // One status line per program, like `test module::name ... ok`.
    if (res.m_ExitCode != 0 || !report.m_Quiet)
    {
        const auto k_P = Agni::MakeAnsiPalette(report.m_Color);
        std::cout << "program " << outcome.m_RelPath << " ... ";
        if (res.m_ExitCode == 0)
        {
            std::cout << k_P.m_GreenBold << "ok" << k_P.m_Reset << '\n';
        }
        else
        {
            std::cout << k_P.m_RedBold << "FAILED" << k_P.m_Reset
                      << (res.m_Program ? " (exit " + std::to_string(res.m_ExitCode) + ")" : std::string(" (build)"))
                      << '\n';
        }
    }
    std::cout.flush();
    std::cerr.flush();
}

struct ScopedProfileEnvGuard
{
    bool m_Active = false;
    std::optional<std::string> m_Previous;

    ScopedProfileEnvGuard() = default;
    ~ScopedProfileEnvGuard()
    {
        if (!m_Active)
        {
            return;
        }
        if (m_Previous.has_value())
        {
            const Agni::ProcessVariable k_Restore("LLVM_PROFILE_FILE", *m_Previous);
            (void)k_Restore.Apply();
        }
        else
        {
            const Agni::ProcessVariable k_Unset("LLVM_PROFILE_FILE");
            (void)k_Unset.Apply();
        }
    }
    ScopedProfileEnvGuard(const ScopedProfileEnvGuard&) = delete;
    auto operator=(const ScopedProfileEnvGuard&) -> ScopedProfileEnvGuard& = delete;

    void Set(const std::string& pattern)
    {
        if (!m_Active)
        {
            if (const auto k_Prev = Agni::TryEnvironmentValue("LLVM_PROFILE_FILE"); k_Prev && k_Prev->has_value())
            {
                m_Previous = **k_Prev;
            }
            m_Active = true;
        }
        const Agni::ProcessVariable k_Var("LLVM_PROFILE_FILE", pattern);
        (void)k_Var.Apply();
    }
};

struct ParsedPanic
{
    std::string m_File;
    uint64_t m_Line = 0u;
    std::string m_Message;
};

auto ParseU64Digits(std::string_view text) -> std::optional<uint64_t>
{
    if (text.empty())
    {
        return std::nullopt;
    }
    uint64_t value = 0u;
    const auto [k_Ptr, k_Ec] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (k_Ec != std::errc{} || k_Ptr != text.data() + text.size())
    {
        return std::nullopt;
    }
    return value;
}

auto IsPanicCodeToken(std::string_view tok) -> bool
{
    if (tok.size() != 5u || tok[0] != 'P')
    {
        return false;
    }
    for (size_t i = 1u; i < 5u; ++i)
    {
        if (tok[i] < '0' || tok[i] > '9')
        {
            return false;
        }
    }
    return true;
}

// Parses `<file>:<line>:<col>: <message>` or `<file>:<line>: <message>`, safe for Windows drive letters.
auto ParseLocationPrefix(std::string_view line, ParsedPanic& out) -> bool
{
    const size_t k_ColonSpace = line.find(": ");
    if (k_ColonSpace == std::string_view::npos)
    {
        return false;
    }
    const std::string_view k_Head = line.substr(0, k_ColonSpace);
    const std::string_view k_Tail = line.substr(k_ColonSpace + 2u);
    const size_t k_LastColon = k_Head.rfind(':');
    if (k_LastColon == std::string_view::npos)
    {
        return false;
    }
    const auto k_NumA = ParseU64Digits(k_Head.substr(k_LastColon + 1u));
    if (!k_NumA)
    {
        return false;
    }
    const std::string_view k_BeforeLast = k_Head.substr(0, k_LastColon);
    const size_t k_PrevColon = k_BeforeLast.rfind(':');
    if (k_PrevColon != std::string_view::npos)
    {
        if (const auto k_NumB = ParseU64Digits(k_BeforeLast.substr(k_PrevColon + 1u)))
        {
            const std::string_view k_File = k_BeforeLast.substr(0, k_PrevColon);
            if (!k_File.empty())
            {
                out.m_File = std::string(k_File);
                out.m_Line = *k_NumB;
                out.m_Message = std::string(k_Tail);
                return true;
            }
        }
    }
    if (!k_BeforeLast.empty())
    {
        out.m_File = std::string(k_BeforeLast);
        out.m_Line = *k_NumA;
        out.m_Message = std::string(k_Tail);
        return true;
    }
    return false;
}

auto ParsePanicFromStderr(std::string_view err, std::string_view fallbackMsg) -> std::optional<ParsedPanic>
{
    size_t pos = 0u;
    std::optional<ParsedPanic> parsed;
    while (pos <= err.size())
    {
        const size_t k_Nl = err.find('\n', pos);
        std::string_view line = (k_Nl == std::string_view::npos) ? err.substr(pos) : err.substr(pos, k_Nl - pos);
        if (!line.empty() && line.back() == '\r')
        {
            line.remove_suffix(1u);
        }
        if (const size_t k_At = line.find("panicked at "); k_At != std::string_view::npos)
        {
            ParsedPanic candidate;
            if (ParseLocationPrefix(line.substr(k_At + 12u), candidate))
            {
                return candidate;
            }
        }
        if (!parsed)
        {
            ParsedPanic candidate;
            if (ParseLocationPrefix(line, candidate))
            {
                const std::string_view k_Msg = candidate.m_Message;
                if (k_Msg.starts_with('P') && k_Msg.size() >= 5u && IsPanicCodeToken(k_Msg.substr(0, 5u)))
                {
                    return candidate;
                }
                parsed = std::move(candidate);
            }
        }
        if (!parsed &&
            (line.find("panic[P") != std::string_view::npos || line.find("panicked") != std::string_view::npos))
        {
            ParsedPanic candidate;
            candidate.m_Message = std::string(line);
            parsed = std::move(candidate);
        }
        if (k_Nl == std::string_view::npos)
        {
            break;
        }
        pos = k_Nl + 1u;
    }
    if (parsed)
    {
        return parsed;
    }
    if (!fallbackMsg.empty())
    {
        return ParsedPanic{"", 0u, std::string(fallbackMsg)};
    }
    return std::nullopt;
}

void EmitTestJsonReport(const ProjectReport& report, const std::string& packageName, int code,
                        const std::string& diagnostic, const std::string& message,
                        const std::vector<uint64_t>& unitDurationsMs, const std::vector<uint64_t>& progDurationsMs,
                        uint64_t totalDurationMs, const CoverageSummary* coverage, bool includeCoverageTopLevel)
{
    Agni::Progress::Stop();
    std::cout << "{\"schema_version\":\"1.0\",\"component\":" << Agni::Support::JsonString(Agni::k_ToolName)
              << ",\"tool_version\":"
                 "\"" AGNI_COMPILER_VERSION "\",\"command\":"
              << Agni::Support::JsonString(report.m_Command)
              << ",\"status\":" << Agni::Support::JsonString(code == 0 ? "success" : "error")
              << ",\"exit_code\":" << code << ",\"offline\":" << (report.m_Offline ? "true" : "false")
              << ",\"target_model\":" << Agni::TargetDescriptionJson(*report.m_Target)
              << ",\"locked\":" << (report.m_Locked ? "true" : "false") << ",\"phases\":[";
    bool first = true;
    for (const auto& phase : report.m_Phases)
    {
        if (!first)
        {
            std::cout << ',';
        }
        first = false;
        std::cout << "{\"name\":" << Agni::Support::JsonString(phase.m_Name)
                  << ",\"milliseconds\":" << phase.m_Milliseconds
                  << ",\"cache_hit\":" << (phase.m_CacheHit ? (*phase.m_CacheHit ? "true" : "false") : "null") << '}';
    }
    std::cout << "],\"packages\":" << (report.m_Graph ? Project::RenderGraphJson(*report.m_Graph) : "[]");
    if (report.m_Compiler)
    {
        std::cout << ",\"compiler_report_json\":" << Agni::Support::JsonString(report.m_Compiler->m_Out)
                  << ",\"compiler_stderr\":" << Agni::Support::JsonString(report.m_Compiler->m_Err)
                  << ",\"compiler_output_truncated\":" << (report.m_Compiler->m_Truncated ? "true" : "false");
    }
    if (report.m_Program)
    {
        std::cout << ",\"program_stdout\":" << Agni::Support::JsonString(report.m_Program->m_Out)
                  << ",\"program_stderr\":" << Agni::Support::JsonString(report.m_Program->m_Err)
                  << ",\"program_output_truncated\":" << (report.m_Program->m_Truncated ? "true" : "false");
    }
    std::cout << ",\"tests\":[";
    first = true;
    for (const auto& test : report.m_Tests)
    {
        if (!first)
        {
            std::cout << ',';
        }
        first = false;
        std::cout << "{\"path\":" << Agni::Support::JsonString(test.m_Path) << ",\"exit_code\":" << test.m_ExitCode
                  << ",\"compiler_report_json\":" << Agni::Support::JsonString(test.m_CompilerJson)
                  << ",\"stdout\":" << Agni::Support::JsonString(test.m_Out)
                  << ",\"stderr\":" << Agni::Support::JsonString(test.m_Err)
                  << ",\"output_truncated\":" << (test.m_OutputTruncated ? "true" : "false") << '}';
    }
    std::cout << ']';
    if (report.m_UnitRan)
    {
        std::size_t passed = 0u;
        std::size_t skipped = 0u;
        std::cout << ",\"test_cases\":[";
        first = true;
        for (const auto& test : report.m_UnitTests)
        {
            passed += test.m_Status == "pass" ? 1u : 0u;
            skipped += test.m_Status == "skipped" ? 1u : 0u;
            std::cout << (first ? "" : ",") << "{\"module\":" << Agni::Support::JsonString(test.m_Module)
                      << ",\"name\":" << Agni::Support::JsonString(test.m_Name) << ",\"expected_panic\":"
                      << (test.m_ExpectedPanic.empty() ? "null" : Agni::Support::JsonString(test.m_ExpectedPanic))
                      << ",\"serial\":" << (test.m_Serial ? "true" : "false") << ",\"tags\":[";
            for (std::size_t ti = 0u; ti < test.m_Tags.size(); ++ti)
            {
                std::cout << (ti ? "," : "") << Agni::Support::JsonString(test.m_Tags[ti]);
            }
            std::cout << "],\"status\":" << Agni::Support::JsonString(test.m_Status)
                      << ",\"message\":" << Agni::Support::JsonString(test.m_Message)
                      << ",\"stdout\":" << Agni::Support::JsonString(test.m_Out)
                      << ",\"stderr\":" << Agni::Support::JsonString(test.m_Err) << '}';
            first = false;
        }
        std::cout << "],\"test_summary\":{\"passed\":" << passed
                  << ",\"failed\":" << (report.m_UnitTests.size() - passed - skipped) << ",\"skipped\":" << skipped
                  << ",\"filtered\":" << report.m_UnitFiltered << '}';
    }

    // Pillar 4b: structured `results` + `summary` covering both unit tests and integration programs.
    std::size_t sumPassed = 0u;
    std::size_t sumFailed = 0u;
    std::size_t sumSkipped = 0u;
    std::cout << ",\"results\":[";
    first = true;
    for (std::size_t i = 0u; i < report.m_UnitTests.size(); ++i)
    {
        const auto& u = report.m_UnitTests[i];
        const std::string_view k_Status = u.m_Status == "pass"      ? "passed"
                                          : u.m_Status == "skipped" ? "skipped"
                                                                    : "failed";
        if (k_Status == "passed")
        {
            ++sumPassed;
        }
        else if (k_Status == "skipped")
        {
            ++sumSkipped;
        }
        else
        {
            ++sumFailed;
        }
        const uint64_t k_DurMs = i < unitDurationsMs.size() ? unitDurationsMs[i] : 0u;
        const std::optional<ParsedPanic> k_Panic =
            k_Status == "failed" ? ParsePanicFromStderr(u.m_Err, u.m_Message) : std::nullopt;
        std::cout << (first ? "" : ",") << "{\"package\":" << Agni::Support::JsonString(packageName)
                  << ",\"module\":" << Agni::Support::JsonString(u.m_Module)
                  << ",\"name\":" << Agni::Support::JsonString(u.m_Name)
                  << ",\"status\":" << Agni::Support::JsonString(k_Status) << ",\"duration_ms\":" << k_DurMs
                  << ",\"panic\":";
        if (k_Panic)
        {
            std::cout << "{\"file\":" << Agni::Support::JsonString(k_Panic->m_File) << ",\"line\":" << k_Panic->m_Line
                      << ",\"message\":" << Agni::Support::JsonString(k_Panic->m_Message) << '}';
        }
        else
        {
            std::cout << "null";
        }
        std::cout << ",\"stdout\":" << Agni::Support::JsonString(u.m_Out) << '}';
        first = false;
    }
    for (std::size_t i = 0u; i < report.m_Tests.size(); ++i)
    {
        const auto& t = report.m_Tests[i];
        const bool k_Passed = (t.m_ExitCode == 0);
        if (k_Passed)
        {
            ++sumPassed;
        }
        else
        {
            ++sumFailed;
        }
        const uint64_t k_DurMs = i < progDurationsMs.size() ? progDurationsMs[i] : 0u;
        const std::optional<ParsedPanic> k_Panic =
            k_Passed ? std::nullopt : ParsePanicFromStderr(t.m_Err, "exited with code " + std::to_string(t.m_ExitCode));
        const Fs::path k_Rel(t.m_Path);
        std::cout << (first ? "" : ",") << "{\"package\":" << Agni::Support::JsonString(packageName)
                  << ",\"module\":" << Agni::Support::JsonString(k_Rel.stem().string())
                  << ",\"name\":" << Agni::Support::JsonString(t.m_Path)
                  << ",\"status\":" << Agni::Support::JsonString(k_Passed ? "passed" : "failed")
                  << ",\"duration_ms\":" << k_DurMs << ",\"panic\":";
        if (k_Panic)
        {
            std::cout << "{\"file\":" << Agni::Support::JsonString(k_Panic->m_File) << ",\"line\":" << k_Panic->m_Line
                      << ",\"message\":" << Agni::Support::JsonString(k_Panic->m_Message) << '}';
        }
        else
        {
            std::cout << "null";
        }
        std::cout << ",\"stdout\":" << Agni::Support::JsonString(t.m_Out) << '}';
        first = false;
    }
    std::cout << "],\"summary\":{\"passed\":" << sumPassed << ",\"failed\":" << sumFailed
              << ",\"skipped\":" << sumSkipped << ",\"duration_ms\":" << totalDurationMs << '}';

    if (includeCoverageTopLevel && coverage != nullptr)
    {
        std::cout << ',' << FormatCoverageJsonFields(*coverage);
    }

    if (report.m_Graph && !report.m_Graph->m_Warnings.empty())
    {
        std::cout << ",\"warnings\":[";
        for (std::size_t i = 0u; i < report.m_Graph->m_Warnings.size(); ++i)
        {
            std::cout << (i ? "," : "") << Agni::Support::JsonString(report.m_Graph->m_Warnings[i]);
        }
        std::cout << ']';
    }
    std::cout << ",\"diagnostics\":[";
    if (!diagnostic.empty())
    {
        std::cout << "{\"code\":" << Agni::Support::JsonString(diagnostic)
                  << ",\"message\":" << Agni::Support::JsonString(message) << '}';
    }
    std::cout << "]}\n";
    std::cout.flush();
}

auto RunBundledProgram(const Fs::path& executable, size_t slot, const ExecutionPlan* executionPlan = nullptr,
                       const std::optional<std::string>& profileFilePattern = std::nullopt)
    -> std::expected<CompileResult, Cp::Error>
{
    CompileResult result;
    const auto k_PhaseStart = std::chrono::steady_clock::now();
    const auto k_Argv = executionPlan != nullptr
                            ? BuildRunnerArgv(*executionPlan, executable, {"--agni-run-prog=" + std::to_string(slot)})
                            : std::vector<std::string>{executable.string(), "--agni-run-prog=" + std::to_string(slot)};
    std::vector<std::pair<std::string, std::string>> childEnv;
    if (profileFilePattern.has_value())
    {
        childEnv.emplace_back("LLVM_PROFILE_FILE", *profileFilePattern);
    }
    auto proc = Agni::TryCaptureProcess(k_Argv, Agni::Cli::k_ProgramOutputLimit, false, 0, nullptr, nullptr,
                                        childEnv.empty() ? nullptr : &childEnv, nullptr, false, true);
    if (!proc)
    {
        return std::unexpected(Cp::Error("PKG0002", proc.error()));
    }
    result.m_Program = std::move(*proc);
    result.m_Phases.push_back({"execution", Agni::Cli::ElapsedMilliseconds(k_PhaseStart), std::nullopt});
    if (result.m_Program->m_Err.find("agni-frame ") != std::string::npos)
    {
        std::string warning;
        result.m_Program->m_Err = SymbolizeLog(executable, result.m_Program->m_Err, warning);
        if (!warning.empty())
        {
            result.m_Program->m_Err += std::string(Agni::k_ToolName) + ": warning: " + warning + "\n";
        }
    }
    result.m_ExitCode = result.m_Program->m_ExitCode;
    return result;
}

auto WatchInterruptedFlag() noexcept -> std::atomic<bool>&
{
    static std::atomic<bool> sInterrupted{false};
    return sInterrupted;
}

void OnWatchSignal(int /*sig*/)
{
    WatchInterruptedFlag().store(true);
}

auto ConfigKeyForLedger(const ProjectBuild& projectBuild, const Project::FeatureSets& featureSets) -> std::string
{
    const std::string k_Target =
        projectBuild.m_Selected.m_Name != nullptr ? std::string(projectBuild.m_Selected.m_Name) : std::string("host");
    std::string key = k_Target + "|" + (projectBuild.m_Options.m_Build.m_Release ? "release" : "dev") + "|features=";
    bool firstPkg = true;
    for (const auto& entry : featureSets)
    {
        const auto& pkgId = entry.first;
        const auto& feats = entry.second;
        const std::set<std::string> k_Sorted(feats.begin(), feats.end());
        if (k_Sorted.empty())
        {
            continue;
        }
        if (!firstPkg)
        {
            key += ';';
        }
        firstPkg = false;
        key += pkgId;
        key += '=';
        bool firstFeat = true;
        for (const auto& f : k_Sorted)
        {
            if (!firstFeat)
            {
                key += ',';
            }
            firstFeat = false;
            key += f;
        }
    }
    return key;
}

auto IsTopLevelTestProgramRel(std::string_view rel) -> bool
{
    return rel.starts_with("tests/") && rel.ends_with(".agni") && rel.find('/', 6) == std::string_view::npos;
}

struct SnapshotExclusions
{
    std::set<Fs::path> m_Files;
    std::set<Fs::path> m_Dirs;
};

auto NormalizeSnapshotPath(const Fs::path& root, const Fs::path& candidate, bool resolveFromCwd) -> Fs::path
{
    std::error_code ec;
    const Fs::path k_Abs = candidate.is_absolute() ? candidate
                           : resolveFromCwd        ? Fs::absolute(candidate, ec)
                                                   : (root / candidate);
    const Fs::path k_Norm = Fs::weakly_canonical(k_Abs, ec);
    return (ec ? k_Abs : k_Norm).lexically_normal();
}

auto BuildSnapshotExclusions(const ProjectBuild& projectBuild) -> SnapshotExclusions
{
    SnapshotExclusions exclusions;
    const auto& opts = projectBuild.m_Options;
    const auto& root = projectBuild.m_Root;
    if (!opts.m_Build.m_Timings.empty())
    {
        exclusions.m_Files.insert(NormalizeSnapshotPath(root, opts.m_Build.m_Timings, true));
    }
    if (!opts.m_Test.m_ImpactReport.empty())
    {
        exclusions.m_Files.insert(NormalizeSnapshotPath(root, opts.m_Test.m_ImpactReport, true));
    }
    if (!opts.m_Test.m_CoverageOut.empty())
    {
        exclusions.m_Files.insert(NormalizeSnapshotPath(root, opts.m_Test.m_CoverageOut, true));
    }
    if (!projectBuild.m_EffectiveBuildRoot.empty())
    {
        const Fs::path k_RootNorm = NormalizeSnapshotPath(root, root, false);
        const Fs::path k_BuildNorm = NormalizeSnapshotPath(root, projectBuild.m_EffectiveBuildRoot, false);
        if (k_BuildNorm != k_RootNorm)
        {
            exclusions.m_Dirs.insert(k_BuildNorm);
        }
    }
    return exclusions;
}

auto HasWatchConfigChange(const std::map<std::string, std::string>& prevSnap,
                          const std::map<std::string, std::string>& nextSnap) -> bool
{
    for (const auto& [k_Path, k_Hash] : nextSnap)
    {
        const auto k_It = prevSnap.find(k_Path);
        if ((k_It == prevSnap.end() || k_It->second != k_Hash) && IsGlobalImpactTrigger(k_Path))
        {
            return true;
        }
    }
    for (const auto& [k_Path, k_Hash] : prevSnap)
    {
        (void)k_Hash;
        if (!nextSnap.contains(k_Path) && IsGlobalImpactTrigger(k_Path))
        {
            return true;
        }
    }
    return false;
}

struct FailureLedger
{
    bool m_Valid = false;
    std::set<std::string> m_FailedIds;
};

auto LoadFailureLedger(const Fs::path& path, const std::string& expectedConfig) -> FailureLedger
{
    FailureLedger ledger;
    const auto k_Text = Agni::TryReadWholeFile(path);
    if (!k_Text)
    {
        return ledger;
    }
    std::istringstream in(*k_Text);
    std::string header;
    std::string cfgLine;
    if (!std::getline(in, header) || !std::getline(in, cfgLine))
    {
        return ledger;
    }
    if (!header.empty() && header.back() == '\r')
    {
        header.pop_back();
    }
    if (!cfgLine.empty() && cfgLine.back() == '\r')
    {
        cfgLine.pop_back();
    }
    if (header != "agni-test-failures-v2" || cfgLine != "config=" + expectedConfig)
    {
        return ledger;
    }
    ledger.m_Valid = true;
    for (std::string line; std::getline(in, line);)
    {
        if (!line.empty() && line.back() == '\r')
        {
            line.pop_back();
        }
        if (!line.empty())
        {
            ledger.m_FailedIds.insert(line);
        }
    }
    return ledger;
}

void SaveFailureLedger(const Fs::path& path, const std::string& configKey, const std::set<std::string>& ids)
{
    std::error_code ec;
    Fs::create_directories(path.parent_path(), ec);
    std::string out = "agni-test-failures-v2\nconfig=" + configKey + "\n";
    for (const auto& id : ids)
    {
        out += id;
        out += '\n';
    }
    if (const auto k_Wr = Agni::TryReplaceFileContents(path, out); !k_Wr)
    {
        std::cerr << Agni::k_ToolName << ": warning: failed to save test failure ledger: " << k_Wr.error() << '\n';
    }
}

auto SnapshotAffectedInputs(const Fs::path& root, const Cp::Graph* graph,
                            const SnapshotExclusions* exclusions = nullptr)
    -> std::optional<std::map<std::string, std::string>>
{
    constexpr size_t k_MaxTrackedFiles = 50000;
    constexpr uintmax_t k_MaxHashBytes = uintmax_t{8} << 20u; // 8 MiB; larger assets tracked by size+mtime
    std::map<std::string, std::string> snap;

    const auto k_IsExcluded = [&](const Fs::path& candidate, bool isDir) -> bool
    {
        if (exclusions == nullptr)
        {
            return false;
        }
        const auto& set = isDir ? exclusions->m_Dirs : exclusions->m_Files;
        if (set.empty())
        {
            return false;
        }
        std::error_code normEc;
        const Fs::path k_Norm = Fs::weakly_canonical(candidate, normEc);
        return set.contains((normEc ? candidate : k_Norm).lexically_normal());
    };

    const auto k_WalkTree = [&](const Fs::path& dir, const std::string& prefix) -> bool
    {
        std::error_code ec;
        if (!Fs::exists(dir, ec))
        {
            return false;
        }
        for (Fs::recursive_directory_iterator it(dir, Fs::directory_options::skip_permission_denied, ec), end;
             !ec && it != end; it.increment(ec))
        {
            const Fs::path k_Cur = it->path();
            const std::string k_Name = k_Cur.filename().string();
            if (it->is_directory(ec))
            {
                if (k_Name == ".agni" || k_Name == ".git" || k_Name == "target" || k_Name == "node_modules" ||
                    k_Name.starts_with("build") || k_IsExcluded(k_Cur, true))
                {
                    it.disable_recursion_pending();
                }
                continue;
            }
            if (!it->is_regular_file(ec))
            {
                continue;
            }
            if (k_IsExcluded(k_Cur, false))
            {
                continue;
            }
            if (snap.size() >= k_MaxTrackedFiles)
            {
                return false;
            }
            std::error_code relEc;
            const Fs::path k_Rel = Fs::relative(k_Cur, dir, relEc);
            if (relEc)
            {
                return false;
            }
            const std::string k_Key = prefix + k_Rel.generic_string();
            std::error_code sizeEc;
            const uintmax_t k_Size = Fs::file_size(k_Cur, sizeEc);
            if (sizeEc)
            {
                return false;
            }
            if (k_Size <= k_MaxHashBytes)
            {
                const auto k_Content = Agni::TryReadWholeFile(k_Cur);
                if (!k_Content)
                {
                    return false;
                }
                snap[k_Key] = Agni::HashHex(*k_Content);
            }
            else
            {
                std::error_code mtimeEc;
                const auto k_Mtime = Fs::last_write_time(k_Cur, mtimeEc);
                if (mtimeEc)
                {
                    return false;
                }
                snap[k_Key] =
                    "meta:" + std::to_string(k_Size) + ":" + std::to_string(k_Mtime.time_since_epoch().count());
            }
        }
        return !ec;
    };

    if (!k_WalkTree(root, ""))
    {
        return std::nullopt;
    }
    if (graph)
    {
        std::error_code canonEc;
        const Fs::path k_EntryCanon = Fs::weakly_canonical(root, canonEc);
        std::string graphMeta;
        for (const auto& [k_PkgId, k_Pkg] : graph->m_Packages)
        {
            graphMeta += k_PkgId + "=" + k_Pkg.m_Version + "@" + k_Pkg.m_Root.generic_string() + "\n";
            if (k_PkgId == graph->m_Entry || k_Pkg.m_Root.empty())
            {
                continue;
            }
            std::error_code depEc;
            const Fs::path k_DepCanon = Fs::weakly_canonical(k_Pkg.m_Root, depEc);
            if (!canonEc && !depEc && k_DepCanon == k_EntryCanon)
            {
                continue;
            }
            if (!k_WalkTree(k_Pkg.m_Root, "dep/" + k_PkgId + "/"))
            {
                return std::nullopt;
            }
        }
        snap["__graph__"] = Agni::HashHex(graphMeta);
    }
    return snap;
}

auto LoadAffectedBaseline(const Fs::path& path, const std::string& expectedConfig,
                          std::map<std::string, std::string>& out) -> bool
{
    out.clear();
    const auto k_Text = Agni::TryReadWholeFile(path);
    if (!k_Text)
    {
        return false;
    }
    std::istringstream in(*k_Text);
    std::string header;
    std::string cfgLine;
    if (!std::getline(in, header) || !std::getline(in, cfgLine))
    {
        return false;
    }
    if (!header.empty() && header.back() == '\r')
    {
        header.pop_back();
    }
    if (!cfgLine.empty() && cfgLine.back() == '\r')
    {
        cfgLine.pop_back();
    }
    if (header != "agni-test-baseline-v3" || cfgLine != "config=" + expectedConfig)
    {
        return false;
    }
    for (std::string line; std::getline(in, line);)
    {
        if (!line.empty() && line.back() == '\r')
        {
            line.pop_back();
        }
        const size_t k_Tab = line.find('\t');
        if (k_Tab == std::string::npos)
        {
            return false;
        }
        out[line.substr(0, k_Tab)] = line.substr(k_Tab + 1);
    }
    return true;
}

void SaveAffectedBaseline(const Fs::path& path, const std::string& configKey,
                          const std::map<std::string, std::string>& snap)
{
    std::error_code ec;
    Fs::create_directories(path.parent_path(), ec);
    std::string out = "agni-test-baseline-v3\nconfig=" + configKey + "\n";
    for (const auto& [k_Rel, k_Hash] : snap)
    {
        out += k_Rel;
        out += '\t';
        out += k_Hash;
        out += '\n';
    }
    if (const auto k_Wr = Agni::TryReplaceFileContents(path, out); !k_Wr)
    {
        std::cerr << Agni::k_ToolName << ": warning: failed to save test failure ledger: " << k_Wr.error() << '\n';
    }
}

void WriteTestTimingsReport(const Fs::path& timingsPath, const ProjectReport& report, bool profileTests, double totalMs,
                            int exitCode)
{
    std::string out = "{\"schema\":\"agni-test-timings/1\",\"exit_code\":" + std::to_string(exitCode) +
                      ",\"total_ms\":" + std::to_string(totalMs) +
                      ",\"unit_count\":" + std::to_string(report.m_UnitTests.size()) +
                      ",\"program_count\":" + std::to_string(report.m_Tests.size()) +
                      ",\"unit_filtered\":" + std::to_string(report.m_UnitFiltered) + ",\"phases\":[";
    for (size_t i = 0; i < report.m_Phases.size(); ++i)
    {
        if (i > 0)
        {
            out += ',';
        }
        const auto& p = report.m_Phases[i];
        out += "{\"name\":" + Agni::Support::JsonString(p.m_Name) + ",\"ms\":" + std::to_string(p.m_Milliseconds);
        if (p.m_CacheHit.has_value())
        {
            out += std::string(",\"cache_hit\":") + (*p.m_CacheHit ? "true" : "false");
        }
        out += '}';
    }
    out += ']';
    if (profileTests)
    {
        out += ",\"unit_cases\":[";
        for (size_t i = 0; i < report.m_UnitTests.size(); ++i)
        {
            if (i > 0)
            {
                out += ',';
            }
            const auto& u = report.m_UnitTests[i];
            out += "{\"id\":" + Agni::Support::JsonString("unit::" + u.m_Module + "::" + u.m_Name) +
                   ",\"status\":" + Agni::Support::JsonString(u.m_Status) +
                   ",\"serial\":" + (u.m_Serial ? "true" : "false") + '}';
        }
        out += "],\"program_cases\":[";
        for (size_t i = 0; i < report.m_Tests.size(); ++i)
        {
            if (i > 0)
            {
                out += ',';
            }
            const auto& t = report.m_Tests[i];
            out += "{\"path\":" + Agni::Support::JsonString(t.m_Path) +
                   ",\"exit_code\":" + std::to_string(t.m_ExitCode) + '}';
        }
        out += ']';
    }
    out += "}\n";
    std::error_code ec;
    if (timingsPath.has_parent_path())
    {
        Fs::create_directories(timingsPath.parent_path(), ec);
    }
    if (const auto k_Wr = Agni::TryReplaceFileContents(timingsPath, out); !k_Wr)
    {
        std::cerr << Agni::k_ToolName << ": warning: failed to write test timings report: " << k_Wr.error() << '\n';
    }
}

void EmitTestList(const ProjectReport& report, const std::vector<UnitTestResult>& units,
                  const std::vector<Fs::path>& programs, const Fs::path& root, const std::string& selectionReason)
{
    if (report.m_Json)
    {
        std::string out =
            "{\"schema\":\"agni-test-list/1\",\"selection_reason\":" + Agni::Support::JsonString(selectionReason) +
            ",\"tests\":[";
        for (size_t i = 0; i < units.size(); ++i)
        {
            if (i > 0)
            {
                out += ',';
            }
            const auto& u = units[i];
            out += "{\"id\":" + Agni::Support::JsonString("unit::" + u.m_Module + "::" + u.m_Name) +
                   ",\"module\":" + Agni::Support::JsonString(u.m_Module) +
                   ",\"name\":" + Agni::Support::JsonString(u.m_Name) +
                   ",\"serial\":" + (u.m_Serial ? "true" : "false") +
                   ",\"expected_panic\":" + Agni::Support::JsonString(u.m_ExpectedPanic) + ",\"tags\":[";
            for (size_t j = 0; j < u.m_Tags.size(); ++j)
            {
                if (j > 0)
                {
                    out += ',';
                }
                out += Agni::Support::JsonString(u.m_Tags[j]);
            }
            out += "]}";
        }
        out += "],\"programs\":[";
        for (size_t i = 0; i < programs.size(); ++i)
        {
            if (i > 0)
            {
                out += ',';
            }
            std::error_code relEc;
            const auto k_Rel = Fs::relative(programs[i], root, relEc);
            const std::string k_RelStr = (relEc || k_Rel.empty() ? programs[i] : k_Rel).generic_string();
            out += "{\"id\":" + Agni::Support::JsonString("program::" + k_RelStr) +
                   ",\"path\":" + Agni::Support::JsonString(k_RelStr) +
                   ",\"stem\":" + Agni::Support::JsonString(programs[i].stem().string()) + '}';
        }
        out += "]}\n";
        std::cout << out;
        std::cout.flush();
        return;
    }
    for (const auto& u : units)
    {
        std::cout << "test " << u.m_Module << "::" << u.m_Name;
        if (u.m_Serial)
        {
            std::cout << " [serial]";
        }
        if (!u.m_ExpectedPanic.empty())
        {
            std::cout << " [panics " << u.m_ExpectedPanic << ']';
        }
        if (!u.m_Tags.empty())
        {
            std::cout << " [tags:";
            for (size_t j = 0; j < u.m_Tags.size(); ++j)
            {
                std::cout << (j ? "," : " ") << u.m_Tags[j];
            }
            std::cout << ']';
        }
        std::cout << '\n';
    }
    for (const auto& p : programs)
    {
        std::error_code relEc;
        const auto k_Rel = Fs::relative(p, root, relEc);
        std::cout << "program " << (relEc || k_Rel.empty() ? p : k_Rel).generic_string() << '\n';
    }
    std::cout << units.size() << " unit test(s), " << programs.size() << " program(s) listed\n";
    std::cout.flush();
}

auto RunTestOnce(ProjectReport& report, const ProjectBuild& projectBuild, const Project::FeatureSets& featureSets,
                 const std::string& testFilter) -> std::expected<int, Cp::Error>
{
    const auto k_CmdStart = std::chrono::steady_clock::now();
    const auto& options = projectBuild.m_Options;
    const auto& root = projectBuild.m_Root;
    const std::string k_ConfigKey = ConfigKeyForLedger(projectBuild, featureSets);
    const SnapshotExclusions k_SnapExclusions = BuildSnapshotExclusions(projectBuild);
    SnapshotExclusions baselineExclusions;
    baselineExclusions.m_Dirs = k_SnapExclusions.m_Dirs;
    const Fs::path k_LedgerPath = root / ".agni" / "test-failures.v1";
    const Fs::path k_BaselinePath = root / ".agni" / "test-affected-baseline.v1";
    const Fs::path k_ImpactGraphPath = root / ".agni" / "test-impact-graph.v1";
    const Fs::path k_ReplayDir = root / ".agni" / "replays";

    // I04: forward property-testing CLI flags to unit and integration test binaries via scoped env.
    std::vector<Agni::ProcessVariable> propEnv;
    propEnv.reserve(5);
    propEnv.emplace_back("AGNI_TEST_REPLAY_DIR", k_ReplayDir.string());
    if (options.m_Test.m_Seed.has_value())
    {
        propEnv.emplace_back("AGNI_TEST_SEED", *options.m_Test.m_Seed);
    }
    if (options.m_Test.m_Cases.has_value())
    {
        propEnv.emplace_back("AGNI_TEST_CASES", *options.m_Test.m_Cases);
    }
    if (!options.m_Test.m_Replay.empty())
    {
        propEnv.emplace_back("AGNI_TEST_REPLAY", options.m_Test.m_Replay.string());
    }
    if (options.m_Test.m_NoShrink)
    {
        propEnv.emplace_back("AGNI_TEST_NO_SHRINK", "1");
    }
    for (const auto& var : propEnv)
    {
        (void)var.Apply();
    }
    const std::string k_PackageName =
        report.m_Graph ? report.m_Graph->m_Packages.at(report.m_Graph->m_Entry).m_Name : std::string{};
    const auto k_StartSnapOpt =
        SnapshotAffectedInputs(root, report.m_Graph ? &*report.m_Graph : nullptr, &k_SnapExclusions);
    const auto k_AffectedCurrSnapOpt =
        options.m_Test.m_Affected
            ? SnapshotAffectedInputs(root, report.m_Graph ? &*report.m_Graph : nullptr, &baselineExclusions)
            : std::nullopt;
    const bool k_CoverageActive = options.m_Test.m_Coverage && !options.m_Test.m_List && !options.m_Test.m_NoRun;
    std::error_code covAbsEc;
    const Fs::path k_CoverageDirRaw = projectBuild.m_EffectiveBuildRoot / "coverage";
    const Fs::path k_CoverageDirAbs = Fs::absolute(k_CoverageDirRaw, covAbsEc);
    const Fs::path k_CoverageDir = (covAbsEc ? k_CoverageDirRaw : k_CoverageDirAbs).lexically_normal();
    std::optional<std::string> profileFilePattern;
    ScopedProfileEnvGuard profileEnvGuard;
    std::vector<Fs::path> coverageBinaries;
    std::vector<uint64_t> unitDurationsMs;
    std::vector<uint64_t> progDurationsMs;
    if (k_CoverageActive)
    {
        if (const auto k_Prep = PrepareCoverageDir(k_CoverageDir); !k_Prep)
        {
            return std::unexpected(k_Prep.error());
        }
        profileFilePattern = (k_CoverageDir / "test_%m_%p.profraw").lexically_normal().string();
        profileEnvGuard.Set(*profileFilePattern);
    }
    const auto k_TotalMsNow = [&]() -> uint64_t
    {
        return static_cast<uint64_t>(std::max(0.0, ElapsedMilliseconds(k_CmdStart)));
    };
    const auto k_EmitCoverageAndReport = [&](int finalCode, const std::string& diagCode, const std::string& diagMsg,
                                             bool skipCoverage = false) -> std::expected<int, Cp::Error>
    {
        std::optional<CoverageSummary> covSummary;
        std::string effectiveDiagMsg = diagMsg;
        bool includeCoverageTopLevel = false;
        if (k_CoverageActive && !skipCoverage)
        {
            if (coverageBinaries.empty())
            {
                covSummary.emplace();
            }
            else
            {
                auto covRes = CollectCoverageReport(k_CoverageDir, coverageBinaries, root);
                if (!covRes)
                {
                    if (finalCode == 0)
                    {
                        return std::unexpected(covRes.error());
                    }
                    if (!report.m_Json)
                    {
                        std::cerr << Agni::k_ToolName << ": warning: " << covRes.error().what() << '\n';
                    }
                    else
                    {
                        effectiveDiagMsg += (effectiveDiagMsg.empty() ? "" : "; ") + std::string(covRes.error().what());
                    }
                }
                else
                {
                    covSummary = std::move(*covRes);
                }
            }
            if (covSummary)
            {
                const std::string k_Format =
                    options.m_Test.m_CoverageFormat.empty() ? std::string("json") : options.m_Test.m_CoverageFormat;
                const std::string k_Rendered = k_Format == "lcov"      ? FormatCoverageLcov(*covSummary)
                                               : k_Format == "summary" ? FormatCoverageSummary(*covSummary)
                                                                       : FormatCoverageJson(*covSummary);
                if (!options.m_Test.m_CoverageOut.empty())
                {
                    std::error_code outEc;
                    if (options.m_Test.m_CoverageOut.has_parent_path())
                    {
                        Fs::create_directories(options.m_Test.m_CoverageOut.parent_path(), outEc);
                    }
                    if (const auto k_Wr = Agni::TryReplaceFileContents(options.m_Test.m_CoverageOut, k_Rendered); !k_Wr)
                    {
                        return std::unexpected(
                            Cp::Error("PKG0002", "failed to write coverage report: " + k_Wr.error()));
                    }
                }
                else if (report.m_Json)
                {
                    if (k_Format == "json")
                    {
                        includeCoverageTopLevel = true;
                    }
                    else
                    {
                        std::cerr << k_Rendered;
                        std::cerr.flush();
                    }
                }
                else
                {
                    std::cout << k_Rendered;
                    std::cout.flush();
                }
            }
        }
        if (report.m_Json)
        {
            EmitTestJsonReport(report, k_PackageName, finalCode, diagCode, effectiveDiagMsg, unitDurationsMs,
                               progDurationsMs, k_TotalMsNow(), covSummary ? &*covSummary : nullptr,
                               includeCoverageTopLevel);
        }
        else
        {
            report.Emit(finalCode, diagCode, effectiveDiagMsg);
        }
        return finalCode;
    };

    std::optional<std::set<std::string>> allowedUnitIds;
    std::optional<std::set<std::string>> allowedProgramRels;
    std::string selectionReason = "full";
    std::optional<TestImpactSelection> impactSelection;

    if (options.m_Test.m_Failed)
    {
        const auto k_Ledger = LoadFailureLedger(k_LedgerPath, k_ConfigKey);
        if (!k_Ledger.m_Valid)
        {
            if (!report.m_Json)
            {
                std::cerr << Agni::k_ToolName
                          << ": note: --failed has no compatible failure history; falling back to full suite\n";
            }
            selectionReason = "failed_fallback_full";
        }
        else if (k_Ledger.m_FailedIds.empty())
        {
            if (options.m_Test.m_List)
            {
                EmitTestList(report, {}, {}, root, "failed_empty");
            }
            else if (!report.m_Json)
            {
                std::cout << "no previously failed tests to rerun\n";
                std::cout.flush();
            }
            else
            {
                EmitTestJsonReport(report, k_PackageName, 0, {}, {}, unitDurationsMs, progDurationsMs, k_TotalMsNow(),
                                   nullptr, false);
            }
            return 0;
        }
        else
        {
            allowedUnitIds.emplace();
            allowedProgramRels.emplace();
            for (const auto& id : k_Ledger.m_FailedIds)
            {
                if (id.starts_with("unit::"))
                {
                    allowedUnitIds->insert(id);
                }
                else if (id.starts_with("program::"))
                {
                    allowedProgramRels->insert(id.substr(9));
                }
            }
            selectionReason = "failed";
        }
    }
    else if (options.m_Test.m_Affected)
    {
        std::map<std::string, std::string> prevSnap;
        const auto& currSnapOpt = k_AffectedCurrSnapOpt;
        const auto k_PrevImpactGraph = LoadTestImpactGraph(k_ImpactGraphPath, k_ConfigKey);
        const auto k_PriorLedger = LoadFailureLedger(k_LedgerPath, k_ConfigKey);
        if (!currSnapOpt || !LoadAffectedBaseline(k_BaselinePath, k_ConfigKey, prevSnap))
        {
            if (!report.m_Json)
            {
                std::cerr << Agni::k_ToolName
                          << ": note: --affected has no compatible green baseline; falling back to full suite\n";
            }
            selectionReason = currSnapOpt ? "affected_fallback_no_baseline" : "affected_fallback_incomplete_snapshot";
            TestImpactSelection fallbackSel;
            fallbackSel.m_FallbackFull = true;
            fallbackSel.m_FallbackReason = currSnapOpt ? "no_valid_baseline" : "incomplete_graph";
            fallbackSel.m_SelectionReason = selectionReason;
            fallbackSel.m_ScopeStatus = "fallback_full";
            impactSelection = std::move(fallbackSel);
        }
        else if (k_PrevImpactGraph)
        {
            const auto k_CurrGraph = BuildPackageImpactGraph(root, k_ConfigKey, *currSnapOpt, k_PackageName);
            TestImpactRequest req;
            req.m_Previous = &*k_PrevImpactGraph;
            req.m_Current = &k_CurrGraph;
            req.m_ExpectedConfigKey = k_ConfigKey;
            if (k_PriorLedger.m_Valid)
            {
                req.m_UnresolvedFailures = k_PriorLedger.m_FailedIds;
            }
            impactSelection = SelectAffectedTests(req);
            selectionReason = impactSelection->m_SelectionReason;
            if (!impactSelection->m_FallbackFull)
            {
                std::string nestedFixture;
                for (const auto& rel : impactSelection->m_DeltaNodes)
                {
                    if (rel.starts_with("tests/") && rel.ends_with(".agni") && !IsTopLevelTestProgramRel(rel))
                    {
                        nestedFixture = rel;
                        break;
                    }
                }
                if (!nestedFixture.empty())
                {
                    impactSelection->m_FallbackFull = true;
                    impactSelection->m_FallbackReason = "nested_fixture:" + nestedFixture;
                    impactSelection->m_SelectionReason = "affected_fallback_nested_fixture";
                    impactSelection->m_ScopeStatus = "fallback_full";
                    selectionReason = impactSelection->m_SelectionReason;
                }
            }
            if (!impactSelection->m_FallbackFull)
            {
                allowedUnitIds.emplace();
                allowedProgramRels.emplace();
                for (const auto& id : impactSelection->m_Selected)
                {
                    if (id.starts_with("unit::"))
                    {
                        allowedUnitIds->insert(id);
                    }
                    else if (id.starts_with("program::"))
                    {
                        allowedProgramRels->insert(id.substr(9));
                    }
                }
            }
            else if (!report.m_Json)
            {
                std::cerr << Agni::k_ToolName << ": note: --affected falling back to full suite ("
                          << impactSelection->m_FallbackReason << ")\n";
            }
        }
        else
        {
            const auto& currSnap = *currSnapOpt;
            std::vector<std::string> changed;
            for (const auto& [k_Path, k_Hash] : currSnap)
            {
                const auto k_It = prevSnap.find(k_Path);
                if (k_It == prevSnap.end() || k_It->second != k_Hash)
                {
                    changed.push_back(k_Path);
                }
            }
            for (const auto& [k_Path, k_Hash] : prevSnap)
            {
                if (!currSnap.contains(k_Path))
                {
                    changed.push_back(k_Path);
                }
            }
            bool onlyIntegrationChanged = !changed.empty();
            std::set<std::string> changedIntegrationRels;
            for (const auto& rel : changed)
            {
                if (IsTopLevelTestProgramRel(rel))
                {
                    changedIntegrationRels.insert(rel);
                }
                else
                {
                    onlyIntegrationChanged = false;
                }
            }
            if (changed.empty())
            {
                allowedUnitIds.emplace();
                allowedProgramRels.emplace();
                selectionReason = "affected_no_changes";
            }
            else if (onlyIntegrationChanged)
            {
                allowedUnitIds.emplace();
                allowedProgramRels = std::move(changedIntegrationRels);
                selectionReason = "affected_integration_only";
            }
            else
            {
                if (!report.m_Json)
                {
                    std::cerr
                        << Agni::k_ToolName
                        << ": note: --affected detected library/manifest edit; running full suite conservatively\n";
                }
                selectionReason = "affected_fallback_source_edit";
            }
        }
        if (impactSelection)
        {
            if (options.m_Test.m_ExplainAffected && !report.m_Json)
            {
                std::cerr << FormatAffectedExplanation(*impactSelection);
            }
            if (!options.m_Test.m_ImpactReport.empty())
            {
                std::error_code repEc;
                if (options.m_Test.m_ImpactReport.has_parent_path())
                {
                    Fs::create_directories(options.m_Test.m_ImpactReport.parent_path(), repEc);
                }
                const auto k_RepJson = FormatImpactReportJson(*impactSelection, k_ConfigKey);
                if (const auto k_Wr = Agni::TryReplaceFileContents(options.m_Test.m_ImpactReport, k_RepJson); !k_Wr)
                {
                    std::cerr << Agni::k_ToolName << ": warning: failed to write impact report: " << k_Wr.error()
                              << '\n';
                }
            }
        }
    }

    const auto k_ParseJobCount = [](const std::string& text) -> std::optional<size_t>
    {
        return text.empty() ? std::optional<size_t>{0} : Agni::ParseCount(text);
    };
    const size_t k_TestWorkers =
        k_ParseJobCount(!options.m_Test.m_Jobs.empty() ? options.m_Test.m_Jobs : options.m_Build.m_Jobs).value_or(0);
    if (k_TestWorkers > 0)
    {
        Agni::SetFrontendJobs(k_TestWorkers);
    }

    std::optional<ExecutionPlan> executionPlan;
    if (!options.m_Test.m_NoRun && !options.m_Build.m_Runner.empty())
    {
        const auto k_Doctor = InspectTarget(projectBuild.m_Selected, options.m_Build.m_TargetSdk, false);
        const Fs::path k_Sysroot =
            k_Doctor.m_Sdk.m_Sysroot.empty() ? Fs::path() : k_Doctor.m_Sdk.m_Path / k_Doctor.m_Sdk.m_Sysroot;
        auto plan = ResolveExecutionPlan(projectBuild.m_Selected, options.m_Build.m_Runner, k_Sysroot);
        if (!plan.Runnable())
        {
            return std::unexpected(Cp::Error("PKG0901", "cannot run tests with --runner " + options.m_Build.m_Runner +
                                                            " (reason: " + plan.m_Reason + "): " + plan.m_Remedy));
        }
        executionPlan.emplace(std::move(plan));
    }

    std::vector<std::string> allDiscoveredUnits;
    bool unitDiscoveryComplete = false;
    std::vector<std::string> unitBatchFailures;
    std::vector<UnitTestResult> listedUnits;
    Fs::path builtUnitBinary;
    UnitTestSelectionContext unitSel;
    unitSel.m_AllowedUnitIds = allowedUnitIds ? &*allowedUnitIds : nullptr;
    unitSel.m_AllDiscoveredIds = &allDiscoveredUnits;
    unitSel.m_DiscoveryComplete = &unitDiscoveryComplete;
    unitSel.m_ListedUnits = options.m_Test.m_List ? &listedUnits : nullptr;
    unitSel.m_ExecutionPlan = executionPlan ? &*executionPlan : nullptr;
    unitSel.m_NoRun = options.m_Test.m_NoRun;
    unitSel.m_BuiltBinary = (options.m_Test.m_NoRun || k_CoverageActive) ? &builtUnitBinary : nullptr;
    unitSel.m_UnitDurationsMs = report.m_Json ? &unitDurationsMs : nullptr;
    unitSel.m_BatchFailures = &unitBatchFailures;
    unitSel.m_ProfileFilePattern = profileFilePattern;

    const auto k_PersistFailureLedger =
        [&](bool unitComplete, bool programComplete, const std::set<std::string>& knownProgramRels)
    {
        // Update failure ledger preserving any prior failures that were filtered/skipped/cancelled (V20).
        const auto k_Prior = LoadFailureLedger(k_LedgerPath, k_ConfigKey);
        std::set<std::string> nextFailed = k_Prior.m_Valid ? k_Prior.m_FailedIds : std::set<std::string>{};
        if (unitComplete)
        {
            const std::set<std::string> k_LiveUnits(allDiscoveredUnits.begin(), allDiscoveredUnits.end());
            std::erase_if(nextFailed,
                          [&](const std::string& id)
                          {
                              return id.starts_with("unit::") && !k_LiveUnits.contains(id);
                          });
        }
        if (programComplete)
        {
            std::erase_if(nextFailed,
                          [&](const std::string& id)
                          {
                              return id.starts_with("program::") && !knownProgramRels.contains(id.substr(9));
                          });
        }
        for (const auto& u : report.m_UnitTests)
        {
            const std::string k_Id = "unit::" + u.m_Module + "::" + u.m_Name;
            if (u.m_Status == "fail")
            {
                nextFailed.insert(k_Id);
            }
            else if (u.m_Status == "pass")
            {
                nextFailed.erase(k_Id);
            }
            // Skipped/cancelled tests deliberately retain prior failure status (V20).
        }
        for (const auto& t : report.m_Tests)
        {
            const std::string k_Id = "program::" + t.m_Path;
            if (t.m_ExitCode != 0)
            {
                nextFailed.insert(k_Id);
            }
            else
            {
                nextFailed.erase(k_Id);
            }
        }
        SaveFailureLedger(k_LedgerPath, k_ConfigKey, nextFailed);
    };

    const auto k_AppendBatchFailures = [&](std::string& message)
    {
        for (const auto& bf : unitBatchFailures)
        {
            if (!message.empty())
            {
                message += "; ";
            }
            message += bf;
        }
    };

    // A build failure stops the command. Failed unit tests allow the other
    // programs to run unless --fail-fast was requested.
    size_t unitFailed = 0;
    bool unitBatchFailed = false;
    const bool k_SkipUnitBinary =
        options.m_Test.m_Affected && allowedUnitIds.has_value() && allowedUnitIds->empty() && !options.m_Test.m_List;
    if (!k_SkipUnitBinary)
    {
        const auto k_UnitCode = RunUnitTests(report, projectBuild, featureSets, testFilter, k_TestWorkers, &unitSel);
        if (!k_UnitCode)
        {
            return std::unexpected(k_UnitCode.error());
        }
        if (k_CoverageActive && !builtUnitBinary.empty())
        {
            coverageBinaries.push_back(builtUnitBinary);
        }
        if (*k_UnitCode)
        {
            const size_t k_FailedCount =
                static_cast<size_t>(std::count_if(report.m_UnitTests.begin(), report.m_UnitTests.end(),
                                                  [](const auto& test)
                                                  {
                                                      return test.m_Status == "fail";
                                                  }));
            const bool k_BatchFailed = !unitBatchFailures.empty() || k_FailedCount == 0;
            if (options.m_Test.m_FailFast || !report.m_UnitRan)
            {
                if (report.m_UnitRan)
                {
                    k_PersistFailureLedger(unitDiscoveryComplete, false, {});
                }
                if (!options.m_Build.m_Timings.empty())
                {
                    WriteTestTimingsReport(options.m_Build.m_Timings, report, options.m_Test.m_ProfileTests,
                                           ElapsedMilliseconds(k_CmdStart), *k_UnitCode);
                }
                if (report.m_Json && report.m_UnitRan)
                {
                    std::string diagMsg;
                    if (k_FailedCount > 0)
                    {
                        diagMsg = std::to_string(k_FailedCount) + " test(s) failed";
                    }
                    k_AppendBatchFailures(diagMsg);
                    if (diagMsg.empty() && k_BatchFailed)
                    {
                        diagMsg = "unit test batch exited with code " + std::to_string(*k_UnitCode);
                    }
                    return k_EmitCoverageAndReport(*k_UnitCode, "PKG0010", diagMsg);
                }
                return *k_UnitCode;
            }
            unitFailed = k_FailedCount;
            unitBatchFailed = k_BatchFailed;
        }
    }

    const auto k_AllProgramsRes = TryCollectTestPrograms(root);
    if (!k_AllProgramsRes)
    {
        return std::unexpected(k_AllProgramsRes.error());
    }
    const std::vector<Fs::path>& allPrograms = *k_AllProgramsRes;
    std::set<std::string> allProgramRelSet;
    for (const auto& p : allPrograms)
    {
        std::error_code relEc;
        const auto k_Rel = Fs::relative(p, root, relEc);
        allProgramRelSet.insert((relEc || k_Rel.empty() ? p : k_Rel).generic_string());
    }
    std::vector<Fs::path> files = allPrograms;
    // A program's test name is its file stem (`tests/smoke.agni` -> `smoke`):
    // FILTER and `--exclude` match it by substring like a unit test's `module::name`,
    // and as it has no tags, `--tag` leaves it out. Filtered programs are not built.
    size_t progMatchedOrdinal = 0;
    const auto k_ProgramsFiltered = static_cast<size_t>(
        std::erase_if(files,
                      [&](const Fs::path& file)
                      {
                          const std::string k_Name = file.stem().string();
                          if (!options.m_Test.m_IncludeTags.empty() || k_Name.find(testFilter) == std::string::npos)
                          {
                              return true;
                          }
                          if (std::any_of(options.m_Test.m_Excludes.begin(), options.m_Test.m_Excludes.end(),
                                          [&](const std::string& excluded)
                                          {
                                              return k_Name.find(excluded) != std::string::npos;
                                          }))
                          {
                              return true;
                          }
                          if (allowedProgramRels.has_value())
                          {
                              std::error_code relEc;
                              const auto k_Rel = Fs::relative(file, root, relEc);
                              const std::string k_RelStr = (relEc || k_Rel.empty() ? file : k_Rel).generic_string();
                              if (!allowedProgramRels->contains(k_RelStr))
                              {
                                  return true;
                              }
                          }
                          const bool k_InShard =
                              options.m_Test.m_ShardCount == 0 ||
                              (progMatchedOrdinal % options.m_Test.m_ShardCount) == (options.m_Test.m_ShardIndex - 1);
                          ++progMatchedOrdinal;
                          return !k_InShard;
                      }));

    if (options.m_Test.m_List)
    {
        EmitTestList(report, listedUnits, files, root, selectionReason);
        if (!options.m_Build.m_Timings.empty())
        {
            WriteTestTimingsReport(options.m_Build.m_Timings, report, options.m_Test.m_ProfileTests,
                                   ElapsedMilliseconds(k_CmdStart), 0);
        }
        return 0;
    }

    const auto k_PersistLedgers = [&](int finalCode)
    {
        k_PersistFailureLedger(unitDiscoveryComplete, true, allProgramRelSet);

        if (!options.m_Build.m_Timings.empty())
        {
            WriteTestTimingsReport(options.m_Build.m_Timings, report, options.m_Test.m_ProfileTests,
                                   ElapsedMilliseconds(k_CmdStart), finalCode);
        }

        // Save green affected baseline after a complete unfiltered, unsharded green run
        // (after timings output so a timings file written inside the workspace does not
        // spuriously dirty the very next --affected check).
        const bool k_FullUnfiltered = testFilter.empty() && options.m_Test.m_Excludes.empty() &&
                                      options.m_Test.m_IncludeTags.empty() && options.m_Test.m_ExcludeTags.empty() &&
                                      options.m_Test.m_ShardCount == 0 && !options.m_Test.m_Failed &&
                                      !options.m_Test.m_Affected;
        if (finalCode == 0 && k_FullUnfiltered && k_StartSnapOpt)
        {
            if (const auto k_EndSnap =
                    SnapshotAffectedInputs(root, report.m_Graph ? &*report.m_Graph : nullptr, &k_SnapExclusions))
            {
                // I03.2: verify full start vs end workspace inputs match (additions, edits, removals),
                // excluding generated test/timings/coverage/impact report outputs consistently.
                if (*k_StartSnapOpt == *k_EndSnap)
                {
                    const auto k_BaselineSnap =
                        SnapshotAffectedInputs(root, report.m_Graph ? &*report.m_Graph : nullptr, &baselineExclusions);
                    const auto& snapToSave = k_BaselineSnap ? *k_BaselineSnap : *k_EndSnap;
                    SaveAffectedBaseline(k_BaselinePath, k_ConfigKey, snapToSave);
                    const auto k_Graph = BuildPackageImpactGraph(root, k_ConfigKey, snapToSave, k_PackageName);
                    (void)SaveTestImpactGraph(k_ImpactGraphPath, k_Graph);
                }
            }
        }
    };
    if (!report.m_Graph)
    {
        return std::unexpected(Cp::Error("PKG0010", "missing package graph"));
    }
    const TestPackage k_Tests(*report.m_Graph);
    const std::string& packageName = report.m_Graph->m_Packages.at(report.m_Graph->m_Entry).m_Name;
    if (!k_Tests.HasAlias() && !files.empty())
    {
        std::cerr << Agni::k_ToolName << ": warning: package name '" << packageName
                  << "' is not an import alias, so tests/*.agni cannot import the "
                     "package "
                     "by name\n";
    }
    else if (k_Tests.IsAliasShadowedByDependency() && !files.empty() && !report.m_Json)
    {
        std::cerr << Agni::k_ToolName << ": warning: package name '" << packageName
                  << "' is shadowed by dependency alias '" << k_Tests.Alias() << "', so tests/*.agni resolve '"
                  << k_Tests.Alias() << "' to that dependency instead of the package under test\n";
    }
    if (options.m_Test.m_NoRun)
    {
        std::error_code ec;
        const std::string_view k_TargetExeSuffix =
            std::string_view(projectBuild.m_Selected.m_Os) == "windows" ? ".exe" : "";
        const std::string k_ProfileName = options.m_Build.m_Profile.empty()
                                              ? (options.m_Build.m_Release ? "release" : "dev")
                                              : options.m_Build.m_Profile;
        const bool k_IsForeignTarget = std::string_view(projectBuild.m_Selected.m_Name) !=
                                       Agni::ResolveDefaultTarget(Agni::NativeTools::BundledDefaultProfile()).m_Name;
        const Fs::path k_TargetBuildRoot = k_IsForeignTarget
                                               ? (projectBuild.m_EffectiveBuildRoot / projectBuild.m_Selected.m_Name)
                                               : projectBuild.m_EffectiveBuildRoot;
        const auto k_TestsDir =
            Fs::absolute(k_TargetBuildRoot / (options.m_Build.m_Release ? "release" : "dev") / "tests", ec)
                .lexically_normal();
        if (ec)
        {
            return std::unexpected(Cp::Error("PKG0002", "cannot resolve tests output directory"));
        }
        if (!files.empty())
        {
            Fs::create_directories(k_TestsDir, ec);
            if (ec)
            {
                return std::unexpected(Cp::Error("PKG0002", "cannot create tests output directory: " + ec.message()));
            }
        }
        const auto k_Doctor = InspectTarget(projectBuild.m_Selected, options.m_Build.m_TargetSdk, false);
        TestTransportManifest manifest;
        manifest.m_Schema = 1;
        manifest.m_Target = projectBuild.m_Selected.m_Name;
        manifest.m_Triple = projectBuild.m_Selected.m_LlvmTriple;
        manifest.m_Profile = k_ProfileName;
        manifest.m_BuildId = Agni::k_CompilerBuildId;
        manifest.m_RuntimeId =
            k_Doctor.m_Sdk.m_RuntimeAbi.empty() ? std::string("embedded") : k_Doctor.m_Sdk.m_RuntimeAbi;
        const auto k_AddBinary = [&](const std::string& id, const std::string& kind, const Fs::path& binPath,
                                     const std::vector<std::string>& extraArgs) -> std::expected<void, Cp::Error>
        {
            const auto k_RelRes = MakeRelativeBundlePath(projectBuild.m_EffectiveBuildRoot, binPath);
            if (!k_RelRes)
            {
                return std::unexpected(Cp::Error("PKG0002", k_RelRes.error()));
            }
            const auto k_Bytes = Agni::TryReadWholeFile(binPath);
            if (!k_Bytes)
            {
                return std::unexpected(Cp::Error("PKG0002", "cannot read built test binary: " + k_Bytes.error()));
            }
            TestBundleArtifact artifact;
            artifact.m_Id = id;
            artifact.m_Kind = kind;
            artifact.m_Executable = *k_RelRes;
            artifact.m_Sha256 = Agni::Sha256Hex(*k_Bytes);
            artifact.m_Mode = "0755";
            artifact.m_Cwd = ".";
            artifact.m_Argv.push_back(*k_RelRes);
            artifact.m_Argv.insert(artifact.m_Argv.end(), extraArgs.begin(), extraArgs.end());
            artifact.m_TimeoutMs = 120000U;
            manifest.m_Tests.push_back(std::move(artifact));
            return {};
        };
        if (!builtUnitBinary.empty() && Fs::is_regular_file(builtUnitBinary, ec) && !ec)
        {
            if (const auto k_Ok = k_AddBinary("unit::" + k_PackageName, "unit", builtUnitBinary, {}); !k_Ok)
            {
                return std::unexpected(k_Ok.error());
            }
        }
        Cp::FeatureSets testFeatureSets = featureSets;
        k_Tests.AddFeatures(testFeatureSets);
        for (const auto& file : files)
        {
            const auto k_Graph = k_Tests.GraphFor(file);
            const auto k_Dest = k_TestsDir / (file.stem().string() + std::string(k_TargetExeSuffix));
            auto compiled = projectBuild.Compile(
                {.m_Graph = k_Graph, .m_ActiveFeatures = testFeatureSets, .m_Destination = k_Dest, .m_SkipRun = true});
            if (!compiled)
            {
                return std::unexpected(compiled.error());
            }
            if (compiled->m_ExitCode != 0)
            {
                report.Emit(compiled->m_ExitCode, "PKG0010", "test build failed: " + file.filename().string());
                return compiled->m_ExitCode;
            }
            std::error_code relEc;
            const auto k_Rel = Fs::relative(file, root, relEc);
            const std::string k_RelSrc = (relEc || k_Rel.empty() ? file : k_Rel).generic_string();
            if (const auto k_Ok = k_AddBinary("program::" + k_RelSrc, "program", k_Dest, {}); !k_Ok)
            {
                return std::unexpected(k_Ok.error());
            }
        }
        const auto k_ManifestJson = EmitTestManifestJson(manifest);
        if (!k_ManifestJson)
        {
            return std::unexpected(Cp::Error("PKG0002", k_ManifestJson.error()));
        }
        Agni::Progress::Stop();
        if (report.m_Json)
        {
            std::cout << *k_ManifestJson;
            std::cout.flush();
        }
        else
        {
            std::cout << "Built " << manifest.m_Tests.size() << " test binary(ies) for " << manifest.m_Target
                      << " (--no-run)\n";
            std::cout.flush();
        }
        return 0;
    }

    if (!files.empty())
    {
        report.m_Compiler.reset();
        report.m_Program.reset();
        Cp::FeatureSets testFeatureSets = featureSets;
        k_Tests.AddFeatures(testFeatureSets);
        std::error_code ec;
        const auto k_AbsTests = Fs::absolute(
            projectBuild.m_EffectiveBuildRoot / (options.m_Build.m_Release ? "release" : "dev") / "tests", ec);
        if (ec)
        {
            return std::unexpected(Cp::Error("PKG0002", "cannot resolve tests output directory"));
        }
        const auto k_TestsDir = k_AbsTests.lexically_normal();
        const auto k_InsideTests = k_TestsDir.lexically_relative(root);
        if (!k_InsideTests.empty() && *k_InsideTests.begin() == ".agni")
        {
            if (const auto k_Ok = Agni::TryRequireNoLinks(root, k_InsideTests, "build output directory"); !k_Ok)
            {
                return std::unexpected(Cp::Error("PKG0002", k_Ok.error()));
            }
        }
        Fs::create_directories(k_TestsDir, ec);
        if (ec)
        {
            return std::unexpected(Cp::Error("PKG0002", "cannot create tests output directory: " + ec.message()));
        }
        const auto k_BundleRes = BuildTestBundle(projectBuild, k_Tests, testFeatureSets, k_TestsDir, files, report);
        if (!k_BundleRes)
        {
            return std::unexpected(k_BundleRes.error());
        }
        const auto& bundle = *k_BundleRes;
        if (k_CoverageActive && !bundle.m_Executable.empty())
        {
            coverageBinaries.push_back(bundle.m_Executable);
        }
        const size_t k_IntegrationWorkers = k_TestWorkers > 0
                                                ? std::min(k_TestWorkers, std::max<size_t>(1, files.size()))
                                                : Agni::DefaultWorkers(files.size());
        const bool k_ParallelIntegration = files.size() > 1 && k_IntegrationWorkers > 1;
        const uint32_t k_DaemonPoolSize =
            k_ParallelIntegration
                ? std::min<uint32_t>(Agni::ResolveDaemonMaxWorkers(),
                                     static_cast<uint32_t>(std::min<size_t>(k_IntegrationWorkers, files.size())))
                : 1U;
        const bool k_TtyProgress = k_ParallelIntegration && Agni::Progress::CurrentMode() == Agni::Progress::Mode::Tty;
        std::vector<IntegrationOutcome> outcomes(files.size());
        std::vector<Fs::path> standaloneBins(files.size());
        std::vector<uint64_t> outcomeDurationsMs(files.size(), 0u);
        std::vector<std::string> labels;
        std::optional<Agni::Progress::Scope> stage;
        if (k_TtyProgress)
        {
            labels.reserve(files.size());
            for (const auto& file : files)
            {
                std::error_code relEc;
                const auto k_Rel = Fs::relative(file, root, relEc);
                labels.push_back((relEc || k_Rel.empty() ? file : k_Rel).generic_string());
            }
            stage.emplace(Agni::Progress::Stage::Tests, files.size());
        }
        std::mutex flushMu;
        size_t nextToFlush = 0;
        bool stoppedAtFailure = false;
        const auto k_FlushOrdered = [&]
        {
            if (report.m_Json)
            {
                return;
            }
            while (!stoppedAtFailure && nextToFlush < files.size() && outcomes[nextToFlush].m_Completed)
            {
                const auto& res = outcomes[nextToFlush].m_Result;
                {
                    const std::lock_guard<std::mutex> k_IoLock(projectBuild.m_Transport.m_VerboseMu);
                    PrintProgramOutcome(report, outcomes[nextToFlush]);
                }
                ++nextToFlush;
                if (res.m_ExitCode != 0 && options.m_Test.m_FailFast)
                {
                    stoppedAtFailure = true;
                }
            }
        };
        Agni::RunPool(
            k_IntegrationWorkers, files.size(),
            [&](size_t idx)
            {
                const auto& file = files[idx];
                if (k_TtyProgress)
                {
                    Agni::Progress::WorkingOn(&labels[idx]);
                }
                auto& outcome = outcomes[idx];
                int code = 0;
                if (bundle.m_Slots[idx].has_value())
                {
                    const auto k_Start = std::chrono::steady_clock::now();
                    auto runRes = RunBundledProgram(bundle.m_Executable, *bundle.m_Slots[idx],
                                                    executionPlan ? &*executionPlan : nullptr, profileFilePattern);
                    outcomeDurationsMs[idx] = static_cast<uint64_t>(std::max(0.0, ElapsedMilliseconds(k_Start)));
                    if (!runRes)
                    {
                        outcome.m_Error = runRes.error();
                        return false;
                    }
                    outcome.m_Result = std::move(*runRes);
                    code = outcome.m_Result.m_ExitCode;
                }
                else
                {
                    // RF1.h (F-001, D-B6): each tests/*.agni program is the entry of
                    // its own package, a copy of the root package (source root,
                    // profiles, libraries, features kept) that also depends on the root
                    // package under its package name, so a test imports the library by
                    // name (`import rhift;`) like a downstream consumer.
                    const auto k_Graph = k_Tests.GraphFor(file);
                    const auto k_Destination = k_TestsDir / (file.stem().string() + Agni::Cli::k_ExecutableSuffix);
                    if (k_CoverageActive)
                    {
                        standaloneBins[idx] = k_Destination;
                    }
                    const uint32_t k_PoolSlot =
                        k_DaemonPoolSize > 1 ? static_cast<uint32_t>(idx % k_DaemonPoolSize) : 0U;
                    const auto k_Start = std::chrono::steady_clock::now();
                    auto compiled = projectBuild.Compile({.m_Graph = k_Graph,
                                                          .m_ActiveFeatures = testFeatureSets,
                                                          .m_Destination = k_Destination,
                                                          .m_SuppressTtyProgress = k_TtyProgress,
                                                          .m_DaemonPoolSlot = k_PoolSlot});
                    uint64_t execMs = static_cast<uint64_t>(std::max(0.0, ElapsedMilliseconds(k_Start)));
                    if (!compiled)
                    {
                        outcome.m_Error = compiled.error();
                        return false;
                    }
                    for (const auto& phase : compiled->m_Phases)
                    {
                        if (phase.m_Name == "execution")
                        {
                            execMs = static_cast<uint64_t>(std::max(0.0, phase.m_Milliseconds));
                        }
                    }
                    outcomeDurationsMs[idx] = execMs;
                    outcome.m_Result = std::move(*compiled);
                    code = outcome.m_Result.m_ExitCode;
                }
                {
                    std::error_code relEc;
                    const auto k_Rel = Fs::relative(file, root, relEc);
                    outcome.m_RelPath = (relEc || k_Rel.empty() ? file : k_Rel).generic_string();
                }
                {
                    const std::lock_guard<std::mutex> k_Lock(flushMu);
                    outcome.m_Completed = true;
                    if (k_TtyProgress)
                    {
                        if (code != 0)
                        {
                            Agni::Progress::Add(Agni::Progress::g_State.m_Failed);
                        }
                        Agni::Progress::Advance();
                    }
                    k_FlushOrdered();
                }
                // A failed program stops the pool (no higher index starts) only with
                // `--fail-fast`; by default every program runs and is reported.
                return code == 0 || !options.m_Test.m_FailFast;
            });
        stage.reset();
        // (index, exit code) of each failed program, in file order.
        std::vector<std::pair<size_t, int>> failures;
        for (size_t idx = 0; idx < files.size(); ++idx)
        {
            auto& outcome = outcomes[idx];
            if (outcome.m_Error)
            {
                return std::unexpected(*outcome.m_Error);
            }
            auto& res = outcome.m_Result;
            if (k_CoverageActive && !standaloneBins[idx].empty())
            {
                coverageBinaries.push_back(standaloneBins[idx]);
            }
            progDurationsMs.push_back(outcomeDurationsMs[idx]);
            report.m_Phases.insert(report.m_Phases.end(), std::make_move_iterator(res.m_Phases.begin()),
                                   std::make_move_iterator(res.m_Phases.end()));
            report.m_Tests.push_back({outcome.m_RelPath, res.m_ExitCode, res.m_Compiler ? res.m_Compiler->m_Out : "",
                                      res.m_Program ? res.m_Program->m_Out : "",
                                      res.m_Program ? res.m_Program->m_Err : "",
                                      res.m_Program && res.m_Program->m_Truncated});
            // JSON: the report's own compiler / program are the first failure's (else
            // the last program's).
            if (report.m_Json && failures.empty())
            {
                report.m_Compiler = std::move(res.m_Compiler);
                report.m_Program = std::move(res.m_Program);
            }
            if (res.m_ExitCode != 0)
            {
                if (options.m_Test.m_FailFast)
                {
                    k_PersistLedgers(res.m_ExitCode);
                    return k_EmitCoverageAndReport(res.m_ExitCode, "PKG0010",
                                                   "test failed: " + files[idx].filename().string());
                }
                failures.emplace_back(idx, res.m_ExitCode);
            }
        }
        if (!report.m_Json)
        {
            const auto k_P = Agni::MakeAnsiPalette(report.m_Color);
            std::cout << "program result: "
                      << (failures.empty() ? std::string(k_P.m_GreenBold) + "ok"
                                           : std::string(k_P.m_RedBold) + "FAILED")
                      << k_P.m_Reset << ". " << files.size() - failures.size() << " passed; " << failures.size()
                      << " failed; " << k_ProgramsFiltered << " filtered out\n";
            for (const auto& [k_Idx, k_Code] : failures)
            {
                std::cout << "  failed: " << outcomes[k_Idx].m_RelPath << " (exit " << k_Code << ")\n";
            }
        }
        if (!failures.empty() || unitFailed || unitBatchFailed)
        {
            // Exit code: 1 for failed unit tests (as before), else the first failed
            // program's own nonzero exit code.
            const int k_Code = (unitFailed || unitBatchFailed) ? 1 : failures.front().second;
            std::string message;
            if (unitFailed)
            {
                message = std::to_string(unitFailed) + " test(s) failed";
            }
            if (unitBatchFailed)
            {
                k_AppendBatchFailures(message);
                if (message.empty())
                {
                    message = "unit test batch failed";
                }
            }
            if (failures.size() == 1)
            {
                message += (message.empty() ? "" : "; ") + std::string("test failed: ") +
                           files[failures.front().first].filename().string();
            }
            else if (!failures.empty())
            {
                message += (message.empty() ? "" : "; ") + std::to_string(failures.size()) + " test programs failed:";
                for (size_t i = 0; i < failures.size(); ++i)
                {
                    message += (i ? ", " : " ") + files[failures[i].first].filename().string();
                }
            }
            k_PersistLedgers(k_Code);
            return k_EmitCoverageAndReport(k_Code, "PKG0010", message);
        }
    }
    else if (k_ProgramsFiltered && !report.m_Json)
    {
        std::cout << "program result: ok. 0 passed; 0 failed; " << k_ProgramsFiltered << " filtered out\n";
    }
    if (unitFailed || unitBatchFailed)
    {
        std::string message;
        if (unitFailed)
        {
            message = std::to_string(unitFailed) + " test(s) failed";
        }
        if (unitBatchFailed)
        {
            k_AppendBatchFailures(message);
            if (message.empty())
            {
                message = "unit test batch failed";
            }
        }
        k_PersistLedgers(1);
        return k_EmitCoverageAndReport(1, "PKG0010", message);
    }
    if (!testFilter.empty() && !options.m_Test.m_Failed && report.m_UnitTests.empty() && files.empty() &&
        (report.m_UnitFiltered > 0 || k_ProgramsFiltered > 0))
    {
        const std::string k_Msg = "no tests matched filter '" + testFilter + "' (" +
                                  std::to_string(report.m_UnitFiltered) + " unit test(s) and " +
                                  std::to_string(k_ProgramsFiltered) + " test program(s) filtered out)";
        k_PersistLedgers(1);
        return k_EmitCoverageAndReport(1, "PKG0010", k_Msg, true);
    }
    k_PersistLedgers(0);
    return k_EmitCoverageAndReport(0, {}, {});
}
} // namespace

auto RunTestCommand(ProjectReport& report, const ProjectBuild& projectBuild, const Project::FeatureSets& featureSets,
                    const std::string& testFilter) -> std::expected<int, Cp::Error>
{
    if (!projectBuild.m_Options.m_Test.m_Watch)
    {
        return RunTestOnce(report, projectBuild, featureSets, testFilter);
    }

    WatchInterruptedFlag().store(false);
    const auto k_PrevInt = std::signal(SIGINT, OnWatchSignal);
    const auto k_PrevTerm = std::signal(SIGTERM, OnWatchSignal);
    size_t maxCycles = 0; // 0 = run until interrupted
    if (const auto k_MaxEnv = Agni::TryEnvironmentValue("AGNI_WATCH_MAX_CYCLES"); k_MaxEnv && *k_MaxEnv)
    {
        maxCycles = Agni::ParseCount(**k_MaxEnv).value_or(0);
    }

    uint64_t generation = 0;
    int lastCode = 0;
    std::optional<ProjectOptions> activeOptions;
    std::optional<ProjectPlan> activePlan;
    std::optional<ProjectReport> activeTemplateReport;
    bool needsReload = false;
    bool reloadFailed = false;
    auto activeExclusions = BuildSnapshotExclusions(projectBuild);
    auto prevSnap = SnapshotAffectedInputs(projectBuild.m_Root, &projectBuild.m_PackageGraph, &activeExclusions)
                        .value_or(std::map<std::string, std::string>{});

    const auto k_MakeCycleBuild = [&](const ProjectBuild& fallbackBuild) -> ProjectBuild
    {
        if (!activeOptions || !activePlan || !activeTemplateReport || !activeTemplateReport->m_Graph ||
            !activeTemplateReport->m_Target)
        {
            return fallbackBuild;
        }
        return ProjectBuild{
            .m_Options = *activeOptions,
            .m_PackageGraph = *activeTemplateReport->m_Graph,
            .m_Command = activeTemplateReport->m_Command,
            .m_Json = activeTemplateReport->m_Json,
            .m_Checking = activePlan->m_LibraryBuild,
            .m_StrictBuild = activePlan->m_StrictBuild,
            .m_Root = activePlan->m_Root,
            .m_CustomCacheRoot = fallbackBuild.m_CustomCacheRoot,
            .m_EffectiveBuildRoot = activePlan->m_EffectiveBuildRoot,
            .m_EffectiveCopyTo = activePlan->m_EffectiveCopyTo,
            .m_ProfileChain = activePlan->m_ProfileChain,
            .m_Selected = *activeTemplateReport->m_Target,
            .m_ProjectLinks = activePlan->m_ProjectLinks,
            .m_CsBuild = activePlan->m_CsBuild,
            .m_InteropLibraries = activePlan->m_InteropLibraries,
            .m_InteropLibraryDirs = activePlan->m_InteropLibraryDirs,
            .m_InteropArchives = activePlan->m_InteropArchives,
            .m_Integration = activePlan->m_Integration ? &*activePlan->m_Integration : nullptr,
            .m_FuzzDirectory = fallbackBuild.m_FuzzDirectory,
            .m_FuzzTarget = fallbackBuild.m_FuzzTarget,
            .m_Transport = fallbackBuild.m_Transport,
        };
    };

    while (!WatchInterruptedFlag().load())
    {
        ++generation;
        if (!report.m_Json)
        {
            std::cerr << "[watch gen=" << generation << "] running tests\n";
            std::cerr.flush();
        }
        if (needsReload)
        {
            ProjectOptions reloadOpts = projectBuild.m_Options;
            ProjectReport reloadReport = report;
            reloadReport.m_Graph.reset();
            reloadReport.m_Phases.clear();
            reloadReport.m_Tests.clear();
            reloadReport.m_UnitTests.clear();
            reloadReport.m_UnitFiltered = 0;
            reloadReport.m_UnitRan = false;
            reloadReport.m_Compiler.reset();
            reloadReport.m_Program.reset();
            auto planRes = ProjectPlan::Create(reloadOpts, reloadReport, projectBuild.m_CustomCacheRoot, false);
            if (!planRes)
            {
                reloadFailed = true;
                lastCode = 1;
                reloadReport.Emit(1, planRes.error().m_Code.empty() ? std::string("PKG0002") : planRes.error().m_Code,
                                  planRes.error().what());
            }
            else
            {
                activeOptions = std::move(reloadOpts);
                activePlan = std::move(*planRes);
                activeTemplateReport = std::move(reloadReport);
                needsReload = false;
                reloadFailed = false;
                const ProjectBuild k_ReloadedBuild = k_MakeCycleBuild(projectBuild);
                activeExclusions = BuildSnapshotExclusions(k_ReloadedBuild);
                prevSnap =
                    SnapshotAffectedInputs(k_ReloadedBuild.m_Root, &k_ReloadedBuild.m_PackageGraph, &activeExclusions)
                        .value_or(std::map<std::string, std::string>{});
            }
        }
        if (!reloadFailed)
        {
            const ProjectBuild k_CycleBuild = k_MakeCycleBuild(projectBuild);
            const Project::FeatureSets& cycleFeatures = activePlan ? activePlan->m_FeatureSets : featureSets;
            ProjectReport cycleReport = activeTemplateReport ? *activeTemplateReport : report;
            cycleReport.m_Phases.clear();
            cycleReport.m_Tests.clear();
            cycleReport.m_UnitTests.clear();
            cycleReport.m_UnitFiltered = 0;
            cycleReport.m_UnitRan = false;
            cycleReport.m_Compiler.reset();
            cycleReport.m_Program.reset();
            auto res = RunTestOnce(cycleReport, k_CycleBuild, cycleFeatures, testFilter);
            if (!res)
            {
                std::signal(SIGINT, k_PrevInt);
                std::signal(SIGTERM, k_PrevTerm);
                return std::unexpected(res.error());
            }
            lastCode = *res;
            std::cout.flush();
            std::cerr.flush();
        }
        if (maxCycles > 0 && generation >= maxCycles)
        {
            break;
        }

        // Wait for content change with 75 ms debounce and 500 ms max burst hold.
        WatchDebouncer debouncer;
        const ProjectBuild k_WatchBuild = k_MakeCycleBuild(projectBuild);
        auto pendingSnap = prevSnap;
        while (!WatchInterruptedFlag().load())
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            auto curSnap = SnapshotAffectedInputs(k_WatchBuild.m_Root, &k_WatchBuild.m_PackageGraph, &activeExclusions)
                               .value_or(std::map<std::string, std::string>{});
            const auto k_Now = std::chrono::steady_clock::now();
            const bool k_HasChange = (curSnap != pendingSnap);
            if (k_HasChange)
            {
                pendingSnap = std::move(curSnap);
            }
            if (debouncer.Update(k_HasChange, k_Now))
            {
                if (reloadFailed || HasWatchConfigChange(prevSnap, pendingSnap))
                {
                    needsReload = true;
                }
                prevSnap = std::move(pendingSnap);
                break;
            }
        }
    }

    std::signal(SIGINT, k_PrevInt);
    std::signal(SIGTERM, k_PrevTerm);
    return lastCode;
}
} // namespace Agni::Cli
