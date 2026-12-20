#include "borrow/check.h"
#include "c_source.hpp"
#include "cli/bench_runner.h"
#include "cli/c_interop.h"
#include "cli/clean_command.h"
#include "cli/compiler_inputs.h"
#include "cli/compiler_transport.h"
#include "cli/fix_command.h"
#include "cli/manifest_bindings.h"
#include "cli/package_command.h"
#include "cli/project_build.h"
#include "cli/project_options.h"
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
#include "doc/check.hpp"
#include "hash.hpp"
#include "integrations/veyl/project_build.h"
#include "lint_policy.hpp"
#include "modules/load.h"
#include "noop.hpp"
#include "platform/environment.h"
#include "platform/files.h"
#include "platform/process_tuning.h"
#include "platform/subprocess.h"
#include "progress.hpp"
#include "project.hpp"
#include "protocol/json_string.h"
#include "sema/check_program.h"
#include "std_snapshot.hpp"
#include "support/fingerprint.h"
#include "support/parse_count.h"
#include "support/tool_name.h"
#include "syntax/lexer.h"
#include "syntax/parser.h"
#include "syntax/selection.h"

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
#ifdef _WIN32
#include <process.h>
#else
#include <fcntl.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace cp = crux::project;
namespace fs = std::filesystem;
namespace {
// `agni doc --open`: hands `target` to the desktop opener and returns at once. The opener is
// never waited on (xdg-open may block until the browser exits); POSIX double-forks so no zombie
// is left, Windows spawns detached. False = Windows could not spawn it, or the POSIX fork failed;
// an `execlp` failure in the POSIX grandchild is not seen (true), since nothing waits on it.
bool open_detached(const std::string& opener, const std::string& target) {
#ifdef _WIN32
    // The CRT joins argv unquoted; a site path holds no `"` on Windows.
    const std::string quoted = "\"" + target + "\"";
    return _spawnlp(_P_DETACH, opener.c_str(), opener.c_str(), quoted.c_str(), nullptr) != -1;
#else
    const pid_t child = fork();
    if (child < 0) {
        return false;
    }
    if (child == 0) {
        setsid();
        if (fork() == 0) {
            const int null = ::open("/dev/null", O_RDWR);
            if (null >= 0) {
                dup2(null, 0);
                dup2(null, 1);
                dup2(null, 2);
            }
            execlp(opener.c_str(), opener.c_str(), target.c_str(), static_cast<char*>(nullptr));
        }
        _exit(0);
    }
    int status = 0;
    waitpid(child, &status, 0);
    return true;
#endif
}
} // namespace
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
        fs::path logical_root;
        const auto root = cp::discover(options.manifest, &logical_root);
        const bool prepare = report.command == "fetch" || report.command == "build" ||
                             report.command == "run" || report.command == "test" || bench_cmd ||
                             fuzz || options.vendor;
        // D-B20: a workspace root without [package] only fetches (the lock of every member);
        // refused before resolve, which would write agni.lock first.
        if (report.command != "fetch" && cp::virtual_workspace_root(root)) {
            throw cp::Error("PKG0001", report.command +
                                           " needs a package; run it in a workspace member "
                                           "(--manifest-path MEMBER/" +
                                           std::string("agni.toml") + ")");
        }
        auto start = std::chrono::steady_clock::now();
        report.graph = cp::resolve(root, report.locked, prepare, report.offline, logical_root);
        // H5.3a: the root package's profile chain (custom profiles inherit dev / release,
        // D-H5.7) and every package's feature set (slice 2: dependents' requests + the CLI's
        // root choice, closed over [features] entries); both reach the compiler in plan v2.
        std::vector<std::string> profile_chain;
        cp::FeatureSets feature_sets;
        {
            const auto& own = report.graph->packages.at(report.graph->entry);
            if (!options.build.profile.empty() && options.build.profile != "dev" &&
                options.build.profile != "release") {
                const auto found = own.profile_inherits.find(options.build.profile);
                if (found == own.profile_inherits.end()) {
                    throw cp::Error("PKG0001", "--profile names no profile of the root package");
                }
                options.build.release = found->second == "release";
                profile_chain = {options.build.profile, found->second};
            }
            feature_sets = cp::resolve_features(*report.graph, {options.build.requested_features,
                                                                !options.build.no_default_features,
                                                                options.build.all_features});
        }
        report.phases.push_back(
            {report.graph->reused_lock ? "locked_graph_validation" : "local_resolution",
             crux::cli::ElapsedMilliseconds(start), report.graph->reused_lock});
        if (report.command == "fetch") {
            const auto cs_fetch = cp::prepare_c_sources(
                *report.graph, feature_sets, *selected,
                profile_chain.empty() ? (options.build.release ? "release" : "dev")
                                      : profile_chain.front(),
                options.build.release ? 2 : 0, options.build.release ? "none" : "full",
                report.offline ? cp::GitFetch::offline : cp::GitFetch::allowed, false);
            cp::record_c_source_lock(root, cs_fetch.lock_rows, report.locked);
            report.Emit(0);
            return 0;
        }
        for (const auto& [id, package] : report.graph->packages) {
            if (id != report.graph->entry &&
                (!package.build_dir.empty() || !package.copy_to.empty())) {
                throw cp::Error("PKG0001", "[build] is root package only; dependency " +
                                               package.name + " sets it");
            }
        }
        const auto& entry_build_pkg = report.graph->packages.at(report.graph->entry);
        const fs::path effective_build_root =
            crux::cli::ResolveBuildRoot(root, options.build.build_dir,
                               entry_build_pkg.build_dir_path.empty()
                                   ? std::nullopt
                                   : std::optional<fs::path>(entry_build_pkg.build_dir_path));
        const fs::path effective_copy_to =
            !options.build.copy_to.empty() ? fs::absolute(options.build.copy_to).lexically_normal()
                                           : entry_build_pkg.copy_to_path;
        if (report.command == "plan") {
            report.Emit(0);
            return 0;
        }
        // VG G3a (PK.2): prepare active [c-source.*] entries across the package graph.
        const auto& cs_entry_pkg = report.graph->packages.at(report.graph->entry);
        const int cs_manifest_opt =
            options.build.release ? cs_entry_pkg.opt_level_release : cs_entry_pkg.opt_level_dev;
        const int cs_opt = !options.build.opt_level.empty() ? (options.build.opt_level[0] - '0')
                           : cs_manifest_opt >= 0           ? cs_manifest_opt
                                                            : (options.build.release ? 2 : 0);
        const auto& cs_manifest_dbg =
            options.build.release ? cs_entry_pkg.debug_release : cs_entry_pkg.debug_dev;
        const std::string cs_dbg = !options.build.debug.empty() ? options.build.debug
                                   : !cs_manifest_dbg.empty()   ? cs_manifest_dbg
                                   : options.build.release      ? "none"
                                                                : "full";
        const auto cs_build = cp::prepare_c_sources(
            *report.graph, feature_sets, *selected,
            profile_chain.empty() ? (options.build.release ? "release" : "dev")
                                  : profile_chain.front(),
            cs_opt, cs_dbg,
            !prepare         ? cp::GitFetch::unprepared
            : report.offline ? cp::GitFetch::offline
                             : cp::GitFetch::allowed,
            prepare, custom_cache ? &custom_cache_root : nullptr);
        if (prepare || !cs_build.lock_rows.empty()) {
            cp::record_c_source_lock(root, cs_build.lock_rows, report.locked);
        }
        // G0.3 Phase 2A: prepare `[c-interop]` headers + source-scanned `import c` / `@import_c`
        // across check (unless --locked), build, run, test, bench, fuzz, and vendor.
        std::vector<fs::path> interop_test_files;
        if (report.command == "test" ||
            (check_or_lint && (options.check.check_tests || options.check.lint_check)) ||
            (report.command == "fix" && options.check.check_tests)) {
            interop_test_files = CollectTestPrograms(root);
        }
        const auto exe_dir = crux::ExecutablePath().parent_path();
        const bool allow_interop_generate = prepare || (check_or_lint && !report.locked);
        const std::vector<std::string> eff_profile_chain =
            profile_chain.empty()
                ? std::vector<std::string>{options.build.release ? "release" : "dev"}
                : profile_chain;
        const CInteropRequest interop{
            .graph = *report.graph,
            .target = *selected,
            .feature_sets = feature_sets,
            .profile_chain = eff_profile_chain,
            .root = root,
            .exe_dir = exe_dir,
            .test_files = interop_test_files,
            .allow_generate = allow_interop_generate,
            .locked = report.locked,
            .vendor = options.vendor,
            .test_command = report.command == "test",
        };
        const auto interop_build = interop.Prepare();
        std::vector<cp::CImport> combined_synthetic_imports = cs_build.synthetic_c_imports;
        combined_synthetic_imports.insert(combined_synthetic_imports.end(),
                                          interop_build.entry_c_imports.begin(),
                                          interop_build.entry_c_imports.end());
        // R6a.9e: build / run / test / fuzz run bind-c for each `[c-import.*]` (its manifest
        // cache makes an unchanged header a no-op that never loads libclang); check / doc only
        // read the cache.
        const ManifestBindings bindings{
            .package = report.graph->packages.at(report.graph->entry),
            .target = *selected,
            .extra_known_names = interop_build.lock_names,
        };
        if (prepare) {
            bindings.Generate(report.locked, options.vendor, cs_build.synthetic_c_imports);
        } else if (report.locked) {
            bindings.CheckLock();
        }
        if ((prepare || report.locked) && !interop_build.lock_rows.empty()) {
            const auto& root_for_lock = report.graph->packages.at(report.graph->entry);
            auto all_lock_rows = cp::read_c_import_lock(root);
            std::vector<cp::CImportLock> target_rows;
            for (const auto& r : all_lock_rows) {
                if (r.target == selected->name && root_for_lock.c_imports.contains(r.name)) {
                    target_rows.push_back(r);
                }
            }
            for (const auto& r : interop_build.lock_rows) {
                target_rows.push_back(r);
            }
            cp::record_c_import_lock(root, root_for_lock, selected->name, target_rows,
                                     report.locked, interop_build.lock_names);
        }
        if (options.vendor) {
            report.Emit(0);
            return 0;
        }
        cp::attach_c_imports(*report.graph, combined_synthetic_imports,
                             interop_build.per_pkg_c_imports);
        std::optional<cp::ProjectArtifacts> ui;
        if (report.graph->project_inputs.contains(report.graph->entry)) {
            const auto began = std::chrono::steady_clock::now();
            ui = cp::PrepareProjectInputs(*report.graph, options.build.release, selected->name);
            report.phases.push_back({ui->phase, crux::cli::ElapsedMilliseconds(began), ui->cached});
        }
        const auto compiler = crux::ExecutablePath();
        bool strict_build = false;
        if (report.command == "build" &&
            (fs::exists(fs::symlink_status(root / "agni-lint.toml")) ||
             (report.graph->root != root &&
              fs::exists(fs::symlink_status(report.graph->root / "agni-lint.toml"))))) {
            try {
                crux::LintResolver resolver({}, cp::kGeneratedSourceTree);
                strict_build = resolver.resolve(root / "agni.toml").build_checks();
            } catch (const std::runtime_error& error) {
                throw cp::Error("PKG0001", "invalid lint policy: " + std::string(error.what()));
            }
        }
        // RF1.h (F-002, D-B6): a library package (entry `lib.agni`, the `agni new --lib` layout)
        // has no `main`, so `build` checks it (no executable) instead of failing E0107.
        // RF2.a2 (history.md#library-output): a `[lib]` table makes `build` link that library
        // instead.
        const auto& root_package = report.graph->packages.at(report.graph->entry);
        const std::string& lib_kind = root_package.lib_kind;
        if (!lib_kind.empty() && (report.command == "run" || report.command == "fuzz")) {
            throw cp::Error("PKG0001",
                            "a [lib] package builds a library: " + std::string(crux::tool_name) +
                                " " + report.command + " has nothing to run");
        }
        const bool library_build =
            report.command == "build" && lib_kind.empty() && root_package.entry.stem() == "lib";
        if (library_build && (!options.build.output.empty() || !options.build.timings.empty() ||
                              !options.build.copy_to.empty())) {
            throw cp::Error("PKG0001", "a library package builds no executable (build checks it): "
                                       "-o / --timings / --copy-to do not apply");
        }
        // CI.2 (project-link-inputs.md): every package's `[target.<selected>] libraries`, split
        // into system names and project library files found in its own confined
        // `library-dirs`; resolved once, before any compiler process starts (PKG0001 spawns none),
        // and the files' digests recorded in / checked against the lock. Commands that link only:
        // check / fetch / a library package's check never read link inputs.
        cp::LinkInputs project_links;
        if (prepare && report.command != "fetch" && !library_build) {
            const auto links_state_dir = std::string(".agni");
            if (!custom_cache) {
                crux::RequireNoLinks(root, fs::path(links_state_dir) / "compiler",
                                     "cache directory");
            }
            project_links = cp::resolve_link_inputs(
                *report.graph, *selected,
                custom_cache ? custom_cache_root : (root / links_state_dir / "compiler"));
            cp::record_link_library_lock(root, *report.graph, selected->name, project_links.files,
                                         report.locked);
            for (const auto& linked : project_links.files) {
                if (linked.dynamic_crt) {
                    // D-CI2-5: lld-link takes both CRTs without an error; say so, once.
                    std::cerr << "warning: [target." << selected->name << "] libraries "
                              << linked.name
                              << " was built for the dynamic C runtime (/MD, msvcrt) but "
                                 "programs link the static one (/MT, libcmt); the executable "
                                 "would carry both. Rebuild it /MT (Rust: -C "
                                 "target-feature=+crt-static)\n";
                }
            }
        }
        std::mutex verbose_mu;
        const CompilerTransport transport{
            .compiler = compiler,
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
            .checking = check_or_lint || library_build,
            .strict_build = strict_build,
            .root = root,
            .custom_cache_root = custom_cache_root,
            .effective_build_root = effective_build_root,
            .effective_copy_to = effective_copy_to,
            .profile_chain = profile_chain,
            .selected = *selected,
            .project_links = project_links,
            .cs_build = cs_build,
            .interop_libraries = interop_build.link_libraries,
            .interop_archives = interop_build.link_archives,
            .integration = ui ? &*ui : nullptr,
            .fuzz_directory = fuzz_directory,
            .fuzz_target = fuzz_target,
            .transport = transport,
        };
        auto run_conventions = [&](const cp::Graph& graph, int& exit_code) -> bool {
            if (exit_code != 0 || !options.check.check_conventions) {
                return false;
            }
            const auto& entry_pkg = graph.packages.at(graph.entry);
            const std::string plan_text = cp::source_plan(graph, feature_sets, profile_chain);
            crux::Source src{entry_pkg.entry.string(), crux::ReadWholeFile(entry_pkg.entry), {}};
            src.validate();
            const auto sp = crux::read_source_plan(src, fs::path(), &plan_text);
            auto tokens = crux::lex(src);
            auto mod = crux::parse(src, tokens);
            auto prog = crux::load_program(src, std::move(mod), entry_pkg.entry.parent_path(),
                                           sp.get(), *selected);
            crux::check(prog, false);
            uint64_t borrow_work = 0;
            crux::check_borrows(prog, borrow_work);
            const auto findings = crux::doc::check_conventions(prog);
            if (findings.empty()) {
                return false;
            }
            exit_code = 1;
            std::string first_msg;
            for (const auto& f : findings) {
                const std::string line_msg = "error[" + f.code + "]: " + f.message;
                if (first_msg.empty()) {
                    first_msg = line_msg;
                }
                if (!report.json && !options.quiet) {
                    std::cerr << line_msg << "\n";
                }
            }
            report.Emit(1, "PKG0010",
                        std::to_string(findings.size()) + " convention violation(s): " + first_msg);
            return true;
        };
        if (report.command == "doc") {
            const auto& graph = *report.graph;
            const auto& entry = graph.packages.at(graph.entry);
            const auto doc_state_dir = std::string(".agni");
            if (!custom_cache) {
                crux::RequireNoLinks(root, fs::path(doc_state_dir) / "compiler", "cache directory");
            }
            const auto cache_root =
                custom_cache ? custom_cache_root : (root / doc_state_dir / "compiler");
            const auto site =
                (options.doc_out.empty() ? root / "build" / "doc" : fs::absolute(options.doc_out))
                    .lexically_normal();
            crux::cli::PlanFile plan(cp::source_plan(graph, feature_sets, profile_chain));
            std::vector<std::string> command{compiler.string(),
                                             "doc",
                                             entry.entry.string(),
                                             "--source-plan",
                                             plan.Path().string(),
                                             "--cache-root",
                                             cache_root.string(),
                                             "--target",
                                             selected->name,
                                             "--format",
                                             "html",
                                             "--out",
                                             site.string()};
            if (!options.build.error_limit.empty()) {
                command.insert(command.end(), {"--error-limit", options.build.error_limit});
            }
            if (!options.priority_flag.empty()) {
                command.push_back("--priority=" + options.priority_flag);
            }
            start = std::chrono::steady_clock::now();
            report.compiler = crux::CaptureProcess(command, SIZE_MAX, false, 0, nullptr, nullptr,
                                                   &diag_environment);
            report.phases.push_back({"compiler_doc", crux::cli::ElapsedMilliseconds(start), std::nullopt});
            int code = report.compiler->exit_code;
            if (code == 0 && options.open_site) {
                // Hand index.html to the desktop's default browser, detached (never waited on).
#ifdef _WIN32
                const std::string opener = "explorer.exe";
#elif defined(__APPLE__)
                const std::string opener = "open";
#else
                const std::string opener = "xdg-open";
#endif
                // No desktop opener: the site is written; the path is in the report.
                (void)open_detached(opener, (site / "index.html").string());
            }
            if (run_conventions(graph, code)) {
                return code;
            }
            report.Emit(code);
            return code;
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
        if (run_conventions(*report.graph, code)) {
            return code;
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
