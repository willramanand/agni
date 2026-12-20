#include "cli/bench_runner.h"
#include "cli/clean_command.h"
#include "cli/compiler_transport.h"
#include "cli/doc_command.h"
#include "cli/fix_command.h"
#include "cli/package_command.h"
#include "cli/project_build.h"
#include "cli/project_options.h"
#include "cli/project_plan.h"
#include "cli/project_report.h"
#include "cli/project_request.h"
#include "cli/relay.h"
#include "cli/test_command.h"
#include "cli/test_inputs.h"
#include "cli_help.hpp"
#include "codegen/pool.hpp"
#include "config.hpp"
#include "daemon.hpp"
#include "diagnostic_render.hpp"
#include "diagnostics/stop.h"
#include "hash.hpp"
#include "lint_policy.hpp"
#include "noop.hpp"
#include "platform/environment.h"
#include "platform/files.h"
#include "platform/process_tuning.h"
#include "platform/subprocess.h"
#include "progress.hpp"
#include "project.hpp"
#include "protocol/json_string.h"
#include "support/fingerprint.h"
#include "support/parse_count.h"
#include "support/tool_name.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <string_view>
#include <thread>

namespace cp = crux::project;
namespace fs = std::filesystem;
int crux::cli::RunProject(const ProjectRequest& invocation) {
    const auto argc = static_cast<int>(invocation.arguments.size());
    const auto* argv = invocation.arguments.data();
    const crux::progress::Session progress_session; // every exit clears the progress line
    ProjectReport report;
    report.command = invocation.Command();
    report.json = invocation.WantsJson();
    const bool is_lint_command = report.command == "lint";
    const bool check_or_lint = report.command == "check" || is_lint_command;
    try {
        ProjectOptions options(invocation, report);
        if (report.command == "help" || report.command == "--help" || report.command == "-h") {
            crux::print_cli_help(report.json ? "never" : options.color_flag);
            return 0;
        }
        if (options.quiet && options.verbose) {
            throw cp::Error("PKG0001", "--quiet and --verbose cannot be combined");
        }
        const bool use_color = crux::resolve_color(options.color_flag, report.json);
        report.style = crux::resolve_diagnostic_style(options.diagnostic_style_flag,
                                                      options.color_flag, report.json);
        const auto* style_name = crux::diagnostic_style_name(*report.style);
        report.color = use_color;
        report.quiet = options.quiet;
        if (report.command != "bench" || !options.priority_flag.empty()) {
            crux::SetProcessPriority(crux::ResolveProcessPriority(options.priority_flag));
        }
        // The terminal line is drawn on the console device: while a child runs, this
        // process's stderr points at the capture file (capture_process).
        const auto progress_mode = (options.quiet && options.progress_flag.empty())
                                       ? crux::progress::Mode::off
                                       : crux::progress::resolve(options.progress_flag, report.json)
                                             .value_or(crux::progress::Mode::off);
        if (!crux::progress::start(progress_mode, progress_mode == crux::progress::Mode::tty)) {
            crux::progress::start(crux::progress::Mode::off);
        }
        // Compiler child inherits the decision (its stderr is captured, so it cannot see the
        // terminal).
        const std::vector<std::pair<std::string, std::string>> progress_environment{
            {"AGNI_PROGRESS", crux::progress::enabled() ? "always" : "never"},
            {"AGNI_INTERNAL_PROGRESS_CONSOLE",
             crux::progress::mode() == crux::progress::Mode::tty ? "1" : ""}};
        const std::vector<std::pair<std::string, std::string>> diag_environment{
            {"AGNI_COLOR", use_color ? "always" : "never"}, {"AGNI_DIAGNOSTIC_STYLE", style_name}};
        if (report.command == "--version") {
            std::cout << "agni " CRUX_COMPILER_VERSION "\n";
            return 0;
        }
        const auto* selected = crux::find_target(options.build.target);
        if (!selected) {
            throw cp::Error("PKG0901", "unknown target profile: " + options.build.target);
        }
        report.target = selected;
        const bool fuzz = report.command == "fuzz";
        const bool bench_cmd = report.command == "bench";
        if (bench_cmd && !options.bench.dev && options.build.profile.empty()) {
            options.build.release = true;
        }
        if ((report.command == "build" || report.command == "run" || report.command == "test" ||
             bench_cmd || fuzz) &&
            !crux::native_target_available(*selected)) {
            throw cp::Error("PKG0901", "target is unavailable in this native host toolchain: " +
                                           options.build.target);
        }
        options.ValidateForCommand(report);
        std::string effective_cache_dir = options.build.cache_dir;
        if (effective_cache_dir.empty()) {
            if (const auto env_cache = crux::AgniEnv("CACHE_DIR");
                env_cache && !env_cache->empty()) {
                effective_cache_dir = *env_cache;
            }
        }
        const bool custom_cache = !effective_cache_dir.empty();
        const fs::path custom_cache_root =
            custom_cache ? fs::absolute(effective_cache_dir).lexically_normal() : fs::path();
        // Slice 5e (D518): a fuzzer build has no `main` (libFuzzer owns it) and needs a target,
        // so fuzzer sets build only through `agni fuzz`; `agni fuzz` takes only fuzzer sets.
        const bool fuzzer_flag = options.build.sanitize.find("fuzzer") != std::string::npos;
        if (fuzzer_flag && !fuzz) {
            throw cp::Error("PKG0001", "fuzzer sanitizer sets build only through `" +
                                           std::string(crux::tool_name) + " fuzz MODULE::FN`");
        }
        if (fuzz && !options.build.sanitize.empty() && !fuzzer_flag) {
            throw cp::Error("PKG0001", std::string(crux::tool_name) +
                                           " fuzz takes --sanitize=fuzzer or address,fuzzer");
        }
        std::string fuzz_target, fuzz_directory;
        if (fuzz) {
            // `<module>::<fn>` of identifier characters (it names a directory under target/fuzz).
            // The directory name spells each `::` as `.` (`:` is not a Windows file name char).
            const auto& name =
                options.positional.size() == 1 ? options.positional[0] : std::string();
            for (size_t k = 0; k < name.size(); ++k) {
                const bool scope = name.compare(k, 2, "::") == 0;
                fuzz_directory += scope ? '.' : name[k];
                k += scope ? 1 : 0;
            }
            bool valid = fuzz_directory.find('.') != std::string::npos &&
                         fuzz_directory.front() != '.' && fuzz_directory.back() != '.' &&
                         fuzz_directory.find("..") == std::string::npos;
            for (char c : fuzz_directory) {
                valid =
                    valid && (std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '.');
            }
            if (!valid) {
                throw cp::Error("PKG0001", "fuzz requires one target MODULE::FN");
            }
            fuzz_target = name;
            options.positional.clear();
        }
        if (RunPackageCommand(options, report)) {
            return 0;
        }
        if (report.command == "clean") {
            if (!options.positional.empty()) {
                throw cp::Error("PKG0001", "clean takes no positional arguments");
            }
            return RunCleanCommand(options.manifest, options.build.build_dir, report);
        }
        static const std::set<std::string> graph_commands = {"fetch", "check", "lint", "fix",
                                                             "build", "run",   "test", "bench",
                                                             "plan",  "doc",   "fuzz"};
        if (report.command == "bind-c" && !options.vendor) {
            throw cp::Error("PKG0001", std::string(crux::tool_name) + " bind-c project mode is " +
                                           std::string(crux::tool_name) + " bind-c --vendor");
        }
        // L3 (D639): `agni test [FILTER]` runs the tests whose name contains FILTER.
        std::string test_filter;
        if ((report.command == "test" || report.command == "bench") &&
            options.positional.size() == 1) {
            test_filter = options.positional[0];
            options.positional.clear();
        }
        if (options.check.inspect_policy && options.positional.size() <= 1) {
            const auto root = cp::discover(options.manifest);
            const auto file = options.positional.empty()
                                  ? root / "agni.toml"
                                  : fs::weakly_canonical(fs::absolute(options.positional[0]));
            const auto relative = file.lexically_relative(root);
            if (relative.empty() || *relative.begin() == ".." || !fs::is_regular_file(file) ||
                (!options.positional.empty() && file.extension() != ".agni")) {
                throw cp::Error("PKG0001",
                                "policy source must be an existing .agni file in this project");
            }
            try {
                crux::LintResolver resolver(cp::virtual_workspace_root(root) ? fs::path{} : root,
                                            cp::kGeneratedSourceTree);
                const auto& policy = resolver.resolve(file);
                std::cout << crux::describe_lint_policy(policy, file, report.json);
                return 0;
            } catch (const std::runtime_error& error) {
                throw cp::Error("PKG0001", "invalid lint policy: " + std::string(error.what()));
            }
        }
        if ((!graph_commands.contains(report.command) && !options.vendor) ||
            !options.positional.empty()) {
            report.suggest_usage = true;
            throw cp::Error("PKG0901", "command is not implemented; consult " +
                                           std::string(crux::tool_name) + " capabilities");
        }
        const ProjectPlan plan(options, report, custom_cache_root, check_or_lint);
        if (plan.action == ProjectAction::kComplete) {
            report.Emit(0);
            return 0;
        }
        const auto& feature_sets = plan.feature_sets;
        const auto& root = plan.root;
        const auto& profile_chain = plan.profile_chain;
        std::mutex verbose_mu;
        const CompilerTransport transport{
            .compiler = plan.compiler,
            .started = invocation.started,
            .progress_environment = progress_environment,
            .diag_environment = diag_environment,
            .daemon_flag = options.build.daemon_flag,
            .verbose = options.verbose && !report.json,
            .explain_cache = options.build.explain_cache,
            .verbose_mu = verbose_mu,
        };
        const ProjectBuild project_build{
            .options = options,
            .package_graph = *report.graph,
            .command = report.command,
            .json = report.json,
            .checking = check_or_lint || plan.library_build,
            .strict_build = plan.strict_build,
            .root = root,
            .custom_cache_root = custom_cache_root,
            .effective_build_root = plan.effective_build_root,
            .effective_copy_to = plan.effective_copy_to,
            .profile_chain = profile_chain,
            .selected = *selected,
            .project_links = plan.project_links,
            .cs_build = plan.cs_build,
            .interop_libraries = plan.interop_libraries,
            .interop_archives = plan.interop_archives,
            .integration = plan.integration ? &*plan.integration : nullptr,
            .fuzz_directory = fuzz_directory,
            .fuzz_target = fuzz_target,
            .transport = transport,
        };
        if (report.command == "doc") {
            return RunDocCommand(project_build, feature_sets, report);
        }
        if (report.command == "test") {
            return RunTestCommand(report, project_build, feature_sets, test_filter);
        }
        if (report.command == "bench") {
            return RunBenchmarks(report, project_build, feature_sets, test_filter);
        }
        if (report.command == "fix") {
            std::string fix_cpu;
            std::vector<std::string> fix_target_features;
            for (const auto& [id, package] : report.graph->packages) {
                const bool root_pkg = id == report.graph->entry;
                if (!root_pkg && (!package.cpus.empty() || !package.target_features.empty())) {
                    throw cp::Error("PKG0001", "[target.*] cpu / features are root package only; "
                                               "dependency " +
                                                   package.name + " sets them");
                }
                if (const auto found = package.cpus.find(selected->name);
                    root_pkg && found != package.cpus.end()) {
                    fix_cpu = found->second;
                }
                if (const auto found = package.target_features.find(selected->name);
                    root_pkg && found != package.target_features.end()) {
                    fix_target_features = found->second;
                }
            }
            const FixRequest fixes{
                .root = root,
                .graph = *report.graph,
                .feature_sets = feature_sets,
                .profile_chain = profile_chain,
                .custom_cache_root = custom_cache_root,
                .custom_cache = custom_cache,
                .selected = *selected,
                .build = options.build,
                .cpu = fix_cpu,
                .target_features = fix_target_features,
                .priority_flag = options.priority_flag,
                .diag_environment = diag_environment,
            };
            if (options.fix.has_migrate) {
                return fixes.RunMigration(options.fix, report);
            }
            std::vector<cp::Graph> fix_test_graphs;
            cp::FeatureSets fix_test_feature_sets = feature_sets;
            if (options.check.check_tests) {
                const auto test_files = CollectTestPrograms(root);
                if (!test_files.empty()) {
                    const TestPackage tests(*report.graph);
                    tests.AddFeatures(fix_test_feature_sets);
                    for (const auto& file : test_files) {
                        fix_test_graphs.push_back(tests.GraphFor(file));
                    }
                }
            }
            return fixes.RunFix(options.dry_run, options.fix.codes, options.check.check_tests,
                                fix_test_graphs, fix_test_feature_sets, report);
        }
        int code = project_build.CompilePrimary(report, feature_sets, options.build.output,
                                                options.check.check_tests ? CompileKind::kUnitTests
                                                                          : CompileKind::kProgram);
        std::string check_fail_diag, check_fail_msg;
        if (code == 0 && check_or_lint && (options.check.check_tests || options.check.lint_check)) {
            const auto test_files = CollectTestPrograms(root);
            if (!test_files.empty()) {
                const TestPackage tests(*report.graph);
                cp::FeatureSets test_feature_sets = feature_sets;
                tests.AddFeatures(test_feature_sets);
                if (!report.json && report.compiler) {
                    crux::cli::Relay(std::cout, report.compiler->out);
                    crux::cli::Relay(std::cerr, report.compiler->err);
                    report.compiler.reset();
                }
                for (const auto& file : test_files) {
                    auto test_graph = tests.GraphFor(file);
                    auto res = project_build.Compile({.graph = test_graph,
                                                      .active_features = test_feature_sets,
                                                      .destination = {}});
                    const int test_code = res.exit_code;
                    const std::string rel_path = fs::relative(file, root).generic_string();
                    if (!report.json && res.compiler) {
                        crux::cli::Relay(std::cout, res.compiler->out);
                        crux::cli::Relay(std::cerr, res.compiler->err);
                    }
                    report.phases.insert(report.phases.end(),
                                         std::make_move_iterator(res.phases.begin()),
                                         std::make_move_iterator(res.phases.end()));
                    report.tests.push_back({rel_path, test_code,
                                            res.compiler ? res.compiler->out : "", "",
                                            res.compiler ? res.compiler->err : "",
                                            res.compiler && res.compiler->truncated});
                    if (test_code != 0 && code == 0) {
                        code = test_code;
                        check_fail_diag = "PKG0010";
                        check_fail_msg = "test check failed: " + file.filename().string();
                        if (report.json && res.compiler) {
                            report.compiler = std::move(res.compiler);
                        }
                    }
                }
            }
        }
        if (code == 0 && EmitConventionViolations(project_build, feature_sets, report)) {
            return 1;
        }
        report.Emit(code, check_fail_diag, check_fail_msg);
        return code;
    } catch (const cp::Error& error) {
        if (!report.json && !report.style) {
            // An earlier invalid option may precede the display flags. Keep this recovery
            // off the successful path and never inspect arguments after the separator.
            std::string_view color, style;
            for (int i = 2; i < argc; ++i) {
                const std::string_view arg(argv[i]);
                if (arg == "--") {
                    break;
                }
                if (arg.starts_with("--color=") && crux::valid_color_value(arg.substr(8))) {
                    color = arg.substr(8);
                } else if (arg.starts_with("--diagnostic-style=") &&
                           crux::valid_diagnostic_style(arg.substr(19))) {
                    style = arg.substr(19);
                }
            }
            report.color = crux::resolve_color(color, false);
            report.style = crux::resolve_diagnostic_style(style, color, false);
        }
        report.Emit(1, error.code, error.what());
        return 1;
    } catch (const std::exception& error) {
        report.Emit(1, "PKG0002", error.what());
        return 1;
    } catch (...) {
        report.Emit(1, "PKG0002", "unexpected project-tool failure");
        return 1;
    }
}
