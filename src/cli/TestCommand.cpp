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
#include "daemon.hpp"
#include "diagnostic_render.hpp"
#include "package/Features.hpp"
#include "platform/Files.hpp"
#include "platform/Subprocess.hpp"
#include "progress.hpp"
#include "support/count/ParseCount.hpp"
#include "support/ToolName.hpp"

namespace Agni::cli {
namespace {
namespace fs = std::filesystem;
namespace cp = Agni::Project;
struct IntegrationOutcome {
  bool completed = false;
  CompileResult result;
  std::optional<cp::Error> error;
  std::string rel_path;
};

void PrintProgramOutcome(const ProjectReport& report,
                         const IntegrationOutcome& outcome) {
  const auto& res = outcome.result;
  const Agni::progress::Hold hold;
  if (res.compiler) {
    if (!report.quiet || res.exit_code != 0) {
      Agni::cli::Relay(std::cout, res.compiler->m_Out);
    }
    Agni::cli::Relay(std::cerr, res.compiler->m_Err);
  }
  if (res.program) {
    Agni::cli::Relay(std::cout, res.program->m_Out);
    Agni::cli::Relay(std::cerr, res.program->m_Err);
  }
  // One status line per program, like `test module::name ... ok`.
  if (res.exit_code != 0 || !report.quiet) {
    const auto p = Agni::ansi_palette(report.color);
    std::cout << "program " << outcome.rel_path << " ... ";
    if (res.exit_code == 0) {
      std::cout << p.green_bold << "ok" << p.reset << '\n';
    } else {
      std::cout << p.red_bold << "FAILED" << p.reset
                << (res.program
                        ? " (exit " + std::to_string(res.exit_code) + ")"
                        : std::string(" (build)"))
                << '\n';
    }
  }
  std::cout.flush();
  std::cerr.flush();
}

std::expected<CompileResult, cp::Error> RunBundledProgram(
    const fs::path& executable, size_t slot) {
  CompileResult result;
  const auto phase_start = std::chrono::steady_clock::now();
  auto proc = Agni::TryCaptureProcess(
      {executable.string(), "--agni-run-prog=" + std::to_string(slot)},
      Agni::cli::kProgramOutputLimit, false, 0, nullptr, nullptr, nullptr,
      nullptr, false, true);
  if (!proc) {
    return std::unexpected(cp::Error("PKG0002", proc.error()));
  }
  result.program = std::move(*proc);
  result.phases.push_back(
      {"execution", Agni::cli::ElapsedMilliseconds(phase_start), std::nullopt});
  if (result.program->m_Err.find("crux-frame ") != std::string::npos) {
    std::string warning;
    result.program->m_Err =
        SymbolizeLog(executable, result.program->m_Err, warning);
    if (!warning.empty()) {
      result.program->m_Err +=
          std::string(Agni::k_ToolName) + ": warning: " + warning + "\n";
    }
  }
  result.exit_code = result.program->m_ExitCode;
  return result;
}
}  // namespace

std::expected<int, cp::Error> RunTestCommand(
    ProjectReport& report, const ProjectBuild& project_build,
    const Project::FeatureSets& feature_sets, const std::string& test_filter) {
  const auto& options = project_build.options;
  const auto& root = project_build.root;
  const size_t test_workers =
      !options.test.jobs.empty() ? *Agni::ParseCount(options.test.jobs)
                                 : (!options.build.jobs.empty()
                                        ? *Agni::ParseCount(options.build.jobs)
                                        : 0);
  if (test_workers > 0) {
    Agni::SetFrontendJobs(test_workers);
  }
  // A build failure stops the command. Failed unit tests allow the other
  // programs to run unless --fail-fast was requested.
  size_t unit_failed = 0;
  const auto unit_code = RunUnitTests(report, project_build, feature_sets,
                                      test_filter, test_workers);
  if (!unit_code) {
    return std::unexpected(unit_code.error());
  }
  if (*unit_code) {
    if (options.test.fail_fast || !report.unit_ran) {
      return *unit_code;
    }
    unit_failed = static_cast<size_t>(
        std::count_if(report.unit_tests.begin(), report.unit_tests.end(),
                      [](const auto& test) { return test.status == "fail"; }));
  }
  std::vector<fs::path> files = CollectTestPrograms(root);
  // A program's test name is its file stem (`tests/smoke.agni` -> `smoke`):
  // FILTER and
  // `--exclude` match it by substring like a unit test's `module::name`, and as
  // it has no tags, `--tag` leaves it out. Filtered programs are not built.
  const size_t programs_filtered =
      static_cast<size_t>(std::erase_if(files, [&](const fs::path& file) {
        const std::string name = file.stem().string();
        if (!options.test.include_tags.empty() ||
            name.find(test_filter) == std::string::npos) {
          return true;
        }
        return std::any_of(options.test.excludes.begin(),
                           options.test.excludes.end(),
                           [&](const std::string& excluded) {
                             return name.find(excluded) != std::string::npos;
                           });
      }));
  const TestPackage tests(*report.graph);
  const std::string& package_name =
      report.graph->m_Packages.at(report.graph->m_Entry).m_Name;
  if (!tests.HasAlias() && !files.empty()) {
    std::cerr << Agni::k_ToolName << ": warning: package name '" << package_name
              << "' is not an import alias, so tests/*.agni cannot import the "
                 "package "
                 "by name\n";
  }
  if (!files.empty()) {
    report.compiler.reset();
    report.program.reset();
    cp::FeatureSets test_feature_sets = feature_sets;
    tests.AddFeatures(test_feature_sets);
    std::error_code ec;
    const auto abs_tests =
        fs::absolute(project_build.effective_build_root /
                         (options.build.release ? "release" : "dev") / "tests",
                     ec);
    if (ec) {
      return std::unexpected(
          cp::Error("PKG0002", "cannot resolve tests output directory"));
    }
    const auto tests_dir = abs_tests.lexically_normal();
    const auto inside_tests = tests_dir.lexically_relative(root);
    if (!inside_tests.empty() && (*inside_tests.begin() == ".agni" ||
                                  *inside_tests.begin() == ".crux")) {
      if (const auto ok = Agni::TryRequireNoLinks(root, inside_tests,
                                                  "build output directory");
          !ok) {
        return std::unexpected(cp::Error("PKG0002", ok.error()));
      }
    }
    fs::create_directories(tests_dir, ec);
    if (ec) {
      return std::unexpected(
          cp::Error("PKG0002", "cannot create tests output directory: " +
                                   ec.message()));
    }
    const auto bundle_res = BuildTestBundle(project_build, tests,
                                            test_feature_sets, tests_dir, files,
                                            report);
    if (!bundle_res) {
      return std::unexpected(bundle_res.error());
    }
    const auto& bundle = *bundle_res;
    const size_t integration_workers =
        test_workers > 0
            ? std::min(test_workers, std::max<size_t>(1, files.size()))
            : Agni::DefaultWorkers(files.size());
    const bool parallel_integration =
        files.size() > 1 && integration_workers > 1;
    const uint32_t daemon_pool_size =
        parallel_integration
            ? std::min<uint32_t>(Agni::resolve_daemon_max_workers(),
                                 static_cast<uint32_t>(std::min<size_t>(
                                     integration_workers, files.size())))
            : 1U;
    const bool tty_progress =
        parallel_integration &&
        Agni::progress::mode() == Agni::progress::Mode::tty;
    std::vector<IntegrationOutcome> outcomes(files.size());
    std::vector<std::string> labels;
    std::optional<Agni::progress::Scope> stage;
    if (tty_progress) {
      labels.reserve(files.size());
      for (const auto& file : files) {
        std::error_code rel_ec;
        const auto rel = fs::relative(file, root, rel_ec);
        labels.push_back((rel_ec || rel.empty() ? file : rel).generic_string());
      }
      stage.emplace(Agni::progress::Stage::tests, files.size());
    }
    std::mutex flush_mu;
    size_t next_to_flush = 0;
    bool stopped_at_failure = false;
    const auto flush_ordered = [&] {
      if (report.json) {
        return;
      }
      while (!stopped_at_failure && next_to_flush < files.size() &&
             outcomes[next_to_flush].completed) {
        const auto& res = outcomes[next_to_flush].result;
        {
          const std::lock_guard<std::mutex> io_lock(
              project_build.transport.verbose_mu);
          PrintProgramOutcome(report, outcomes[next_to_flush]);
        }
        ++next_to_flush;
        if (res.exit_code != 0 && options.test.fail_fast) {
          stopped_at_failure = true;
        }
      }
    };
    Agni::RunPool(integration_workers, files.size(), [&](size_t idx) {
          const auto& file = files[idx];
          if (tty_progress) {
            Agni::progress::working_on(&labels[idx]);
          }
          auto& outcome = outcomes[idx];
          int code = 0;
          if (bundle.slots[idx].has_value()) {
            auto run_res =
                RunBundledProgram(bundle.executable, *bundle.slots[idx]);
            if (!run_res) {
              outcome.error = run_res.error();
              return false;
            }
            outcome.result = std::move(*run_res);
            code = outcome.result.exit_code;
          } else {
            // RF1.h (F-001, D-B6): each tests/*.agni program is the entry of
            // its own package, a copy of the root package (source root,
            // profiles, libraries, features kept) that also depends on the root
            // package under its package name, so a test imports the library by
            // name (`import rhift;`) like a downstream consumer.
            auto graph = tests.GraphFor(file);
            const auto destination = tests_dir / (file.stem().string() +
                                                  Agni::cli::kExecutableSuffix);
            const uint32_t pool_slot =
                daemon_pool_size > 1
                    ? static_cast<uint32_t>(idx % daemon_pool_size)
                    : 0U;
            auto compiled =
                project_build.Compile({.graph = graph,
                                       .active_features = test_feature_sets,
                                       .destination = destination,
                                       .suppress_tty_progress = tty_progress,
                                       .daemon_pool_slot = pool_slot});
            if (!compiled) {
              outcome.error = compiled.error();
              return false;
            }
            outcome.result = std::move(*compiled);
            code = outcome.result.exit_code;
          }
          {
            std::error_code rel_ec;
            const auto rel = fs::relative(file, root, rel_ec);
            outcome.rel_path =
                (rel_ec || rel.empty() ? file : rel).generic_string();
          }
          {
            const std::lock_guard<std::mutex> lock(flush_mu);
            outcome.completed = true;
            if (tty_progress) {
              if (code != 0) {
                Agni::progress::add(Agni::progress::state.failed);
              }
              Agni::progress::advance();
            }
            flush_ordered();
          }
          // A failed program stops the pool (no higher index starts) only with
          // `--fail-fast`; by default every program runs and is reported.
          return code == 0 || !options.test.fail_fast;
        });
    stage.reset();
    // (index, exit code) of each failed program, in file order.
    std::vector<std::pair<size_t, int>> failures;
    for (size_t idx = 0; idx < files.size(); ++idx) {
      auto& outcome = outcomes[idx];
      if (outcome.error) {
        return std::unexpected(*outcome.error);
      }
      auto& res = outcome.result;
      report.phases.insert(report.phases.end(),
                           std::make_move_iterator(res.phases.begin()),
                           std::make_move_iterator(res.phases.end()));
      report.tests.push_back({outcome.rel_path, res.exit_code,
                              res.compiler ? res.compiler->m_Out : "",
                              res.program ? res.program->m_Out : "",
                              res.program ? res.program->m_Err : "",
                              res.program && res.program->m_Truncated});
      // JSON: the report's own compiler / program are the first failure's (else
      // the last program's).
      if (report.json && failures.empty()) {
        report.compiler = std::move(res.compiler);
        report.program = std::move(res.program);
      }
      if (res.exit_code != 0) {
        if (options.test.fail_fast) {
          report.Emit(res.exit_code, "PKG0010",
                      "test failed: " + files[idx].filename().string());
          return res.exit_code;
        }
        failures.emplace_back(idx, res.exit_code);
      }
    }
    if (!report.json) {
      const auto p = Agni::ansi_palette(report.color);
      std::cout << "program result: "
                << (failures.empty() ? std::string(p.green_bold) + "ok"
                                     : std::string(p.red_bold) + "FAILED")
                << p.reset << ". " << files.size() - failures.size()
                << " passed; " << failures.size() << " failed; "
                << programs_filtered << " filtered out\n";
      for (const auto& [idx, code] : failures) {
        std::cout << "  failed: " << outcomes[idx].rel_path << " (exit " << code
                  << ")\n";
      }
    }
    if (!failures.empty() || unit_failed) {
      // Exit code: 1 for failed unit tests (as before), else the first failed
      // program's own nonzero exit code.
      const int code = unit_failed ? 1 : failures.front().second;
      std::string message;
      if (unit_failed) {
        message = std::to_string(unit_failed) + " test(s) failed";
      }
      if (failures.size() == 1) {
        message += (message.empty() ? "" : "; ") +
                   std::string("test failed: ") +
                   files[failures.front().first].filename().string();
      } else if (!failures.empty()) {
        message += (message.empty() ? "" : "; ") +
                   std::to_string(failures.size()) + " test programs failed:";
        for (size_t i = 0; i < failures.size(); ++i) {
          message +=
              (i ? ", " : " ") + files[failures[i].first].filename().string();
        }
      }
      report.Emit(code, "PKG0010", message);
      return code;
    }
  } else if (programs_filtered && !report.json) {
    std::cout << "program result: ok. 0 passed; 0 failed; " << programs_filtered
              << " filtered out\n";
  }
  if (unit_failed) {
    report.Emit(1, "PKG0010", std::to_string(unit_failed) + " test(s) failed");
    return 1;
  }
  report.Emit(0);
  return 0;
}
}  // namespace Agni::cli
