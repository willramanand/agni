#include "cli/TestCommand.hpp"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <iostream>
#include <iterator>
#include <mutex>
#include <optional>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "base/concurrency/WorkerLimits.hpp"
#include "base/concurrency/WorkerPool.hpp"
#include "cli/CompilerTransport.hpp"
#include "cli/ProgramRun.hpp"
#include "cli/ProjectBuild.hpp"
#include "cli/ProjectOptions.hpp"
#include "cli/ProjectReport.hpp"
#include "cli/Relay.hpp"
#include "cli/SymbolizeSupport.hpp"
#include "cli/TestBundle.hpp"
#include "cli/TestInputs.hpp"
#include "cli/UnitTestRunner.hpp"
#include "Daemon.hpp"
#include "DiagnosticRender.hpp"
#include "package/Features.hpp"
#include "platform/Files.hpp"
#include "platform/Subprocess.hpp"
#include "Progress.hpp"
#include "support/count/ParseCount.hpp"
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

auto RunBundledProgram(const Fs::path& executable, size_t slot) -> std::expected<CompileResult, Cp::Error>
{
    CompileResult result;
    const auto k_PhaseStart = std::chrono::steady_clock::now();
    auto proc = Agni::TryCaptureProcess({executable.string(), "--agni-run-prog=" + std::to_string(slot)},
                                        Agni::Cli::k_ProgramOutputLimit, false, 0, nullptr, nullptr, nullptr, nullptr,
                                        false, true);
    if (!proc)
    {
        return std::unexpected(Cp::Error("PKG0002", proc.error()));
    }
    result.m_Program = std::move(*proc);
    result.m_Phases.push_back({"execution", Agni::Cli::ElapsedMilliseconds(k_PhaseStart), std::nullopt});
    if (result.m_Program->m_Err.find("crux-frame ") != std::string::npos)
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
} // namespace

auto RunTestCommand(ProjectReport& report, const ProjectBuild& projectBuild, const Project::FeatureSets& featureSets,
                    const std::string& testFilter) -> std::expected<int, Cp::Error>
{
    const auto& options = projectBuild.m_Options;
    const auto& root = projectBuild.m_Root;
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
    // A build failure stops the command. Failed unit tests allow the other
    // programs to run unless --fail-fast was requested.
    size_t unitFailed = 0;
    const auto k_UnitCode = RunUnitTests(report, projectBuild, featureSets, testFilter, k_TestWorkers);
    if (!k_UnitCode)
    {
        return std::unexpected(k_UnitCode.error());
    }
    if (*k_UnitCode)
    {
        if (options.m_Test.m_FailFast || !report.m_UnitRan)
        {
            return *k_UnitCode;
        }
        unitFailed = static_cast<size_t>(std::count_if(report.m_UnitTests.begin(), report.m_UnitTests.end(),
                                                       [](const auto& test)
                                                       {
                                                           return test.m_Status == "fail";
                                                       }));
    }
    std::vector<Fs::path> files = CollectTestPrograms(root);
    // A program's test name is its file stem (`tests/smoke.agni` -> `smoke`):
    // FILTER and
    // `--exclude` match it by substring like a unit test's `module::name`, and as
    // it has no tags, `--tag` leaves it out. Filtered programs are not built.
    const auto k_ProgramsFiltered = static_cast<size_t>(
        std::erase_if(files,
                      [&](const Fs::path& file)
                      {
                          const std::string k_Name = file.stem().string();
                          if (!options.m_Test.m_IncludeTags.empty() || k_Name.find(testFilter) == std::string::npos)
                          {
                              return true;
                          }
                          return std::any_of(options.m_Test.m_Excludes.begin(), options.m_Test.m_Excludes.end(),
                                             [&](const std::string& excluded)
                                             {
                                                 return k_Name.find(excluded) != std::string::npos;
                                             });
                      }));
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
        if (!k_InsideTests.empty() && (*k_InsideTests.begin() == ".agni" || *k_InsideTests.begin() == ".crux"))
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
        Agni::RunPool(k_IntegrationWorkers, files.size(),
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
                              auto runRes = RunBundledProgram(bundle.m_Executable, *bundle.m_Slots[idx]);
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
                              const auto k_Destination =
                                  k_TestsDir / (file.stem().string() + Agni::Cli::k_ExecutableSuffix);
                              const uint32_t k_PoolSlot =
                                  k_DaemonPoolSize > 1 ? static_cast<uint32_t>(idx % k_DaemonPoolSize) : 0U;
                              auto compiled = projectBuild.Compile({.m_Graph = k_Graph,
                                                                    .m_ActiveFeatures = testFeatureSets,
                                                                    .m_Destination = k_Destination,
                                                                    .m_SuppressTtyProgress = k_TtyProgress,
                                                                    .m_DaemonPoolSlot = k_PoolSlot});
                              if (!compiled)
                              {
                                  outcome.m_Error = compiled.error();
                                  return false;
                              }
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
                    report.Emit(res.m_ExitCode, "PKG0010", "test failed: " + files[idx].filename().string());
                    return res.m_ExitCode;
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
        if (!failures.empty() || unitFailed)
        {
            // Exit code: 1 for failed unit tests (as before), else the first failed
            // program's own nonzero exit code.
            const int k_Code = unitFailed ? 1 : failures.front().second;
            std::string message;
            if (unitFailed)
            {
                message = std::to_string(unitFailed) + " test(s) failed";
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
            report.Emit(k_Code, "PKG0010", message);
            return k_Code;
        }
    }
    else if (k_ProgramsFiltered && !report.m_Json)
    {
        std::cout << "program result: ok. 0 passed; 0 failed; " << k_ProgramsFiltered << " filtered out\n";
    }
    if (unitFailed)
    {
        report.Emit(1, "PKG0010", std::to_string(unitFailed) + " test(s) failed");
        return 1;
    }
    report.Emit(0);
    return 0;
}
} // namespace Agni::Cli
