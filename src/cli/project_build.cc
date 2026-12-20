#include "cli/project_build.h"

#include <algorithm>
#include <chrono>
#include <expected>
#include <filesystem>
#include <iostream>
#include <iterator>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "base/digest.h"
#include "c_source.hpp"
#include "cli/compiler_inputs.h"
#include "cli/compiler_transport.h"
#include "cli/product_publication.h"
#include "cli/program_run.h"
#include "cli/project_options.h"
#include "cli/project_report.h"
#include "compiler_identity.hpp"
#include "diagnostics/diagnostic.h"
#include "diagnostics/stop.h"
#include "driver/identity_record.h"
#include "modules/SourcePlan.hpp"
#include "native_tools.hpp"
#include "noop.hpp"
#include "package/error.h"
#include "package/features.h"
#include "package/package_graph.h"
#include "platform/environment.h"
#include "platform/files.h"
#include "platform/subprocess.h"
#include "progress.hpp"
#include "source/source_file.h"
#include "support/fingerprint.h"
#include "support/count/ParseCount.hpp"
#include "support/tool_name.h"
#include "target.hpp"

namespace crux::cli {
namespace fs = std::filesystem;
namespace {
// D70: run the compiler cache check in the project driver (src/noop.hpp).
// A hit returns the same report without starting a compiler request.
// The compiler handles misses and undecided cases. Test-only:
// AGNI_INTERNAL_NOOP=spawn always spawns (the parity tests compare both
// decisions).
struct InProcessHit {
  crux::ProcessOutput output;
  fs::path executable;
};

// Local to one compilation. Cache probes and generated compiler arguments
// consume the same resolved options, paths and link inputs.
struct BuildPlan {
  const ProjectBuild& build;
  CompileTask task;
  const ProjectOptions& options = build.options;
  const project::Package& entry = task.graph.packages.at(task.graph.entry);
  bool fuzz = build.command == "fuzz";
  ProductPublication publication;

  std::string plan_text;
  fs::path cache_root, report_path;
  std::string library_kind, header;
  std::string debug_level, lto_mode, effective_lto, sanitize_set, sanitize_key;
  int opt = 0;
  int default_opt = 0;
  std::vector<std::string> test_modules;
  std::vector<std::string> link_libraries, link_archives;
  std::string cpu;
  std::vector<std::string> target_features;
  bool effective_dev_shared_deps = false;
  bool noop_missed = false;
  std::string noop_explain;

  BuildPlan(const ProjectBuild& session, CompileTask job)
      : build(session),
        task(std::move(job)),
        publication{.graph = task.graph,
                    .root = build.root,
                    .copy_to = {},
                    .integration = build.checking ? nullptr : build.integration,
                    .verbose = build.transport.verbose,
                    .verbose_mu = build.transport.verbose_mu} {}
  [[nodiscard]] std::expected<void, project::Error> Prepare();
  [[nodiscard]] std::expected<void, project::Error> PrepareOutputs();
  [[nodiscard]] std::expected<void, project::Error> ResolveProfile();
  [[nodiscard]] std::expected<void, project::Error> ResolveLinks();
  std::optional<InProcessHit> CheckCachedBuild(const std::string& option,
                                               const std::string& backend_key);
  [[nodiscard]] std::expected<void, project::Error> ProbeCache(
      CompileResult& out);
  [[nodiscard]] std::expected<void, project::Error> InvokeCompiler(
      CompileResult& out);
  [[nodiscard]] std::expected<void, project::Error> PublishAndRun(
      CompileResult& out) const;
};

std::expected<void, project::Error> BuildPlan::Prepare() {
  if (build.custom_cache_root.empty()) {
    if (const auto ok = crux::TryRequireNoLinks(
            build.root, fs::path(".agni") / "compiler", "cache directory");
        !ok) {
      return std::unexpected(project::Error("PKG0002", ok.error()));
    }
  }
  auto plan_text_res = project::TryRenderSourcePlan(
      task.graph, task.active_features, build.profile_chain);
  if (!plan_text_res) {
    return std::unexpected(plan_text_res.error());
  }
  plan_text = std::move(*plan_text_res);
  cache_root = !build.custom_cache_root.empty()
                   ? build.custom_cache_root
                   : (build.root / ".agni" / "compiler");

  if ((build.command == "build" || build.command == "run") && !build.checking &&
      !fuzz && task.kind == CompileKind::kProgram && !task.skip_run) {
    publication.copy_to = build.effective_copy_to;
  }
  if (const auto ok = PrepareOutputs(); !ok) {
    return ok;
  }
  if (const auto ok = ResolveProfile(); !ok) {
    return ok;
  }
  return ResolveLinks();
}

std::expected<void, project::Error> BuildPlan::PrepareOutputs() {
  // Parallel `tests/*.agni` runs share project settings; never pass a shared
  // timings path across `agni test` workers.
  std::error_code ec;
  if (!options.build.timings.empty() && build.command != "test") {
    const auto abs_timings = fs::absolute(options.build.timings, ec);
    if (ec) {
      return std::unexpected(
          project::Error("PKG0002", "cannot resolve --timings path"));
    }
    report_path = abs_timings;
    if (const auto ok =
            publication.GuardMetadata(report_path, "timings report");
        !ok) {
      return ok;
    }
  }
  // RF2.a2: the root's `[lib]` kind on `agni build` (never the test/bench
  // runners).
  library_kind = build.command == "build" && task.kind == CompileKind::kProgram
                     ? entry.lib_kind
                     : std::string();
  if (library_kind == "reloadable" && options.build.release) {
    return std::unexpected(project::Error(
        "PKG0001",
        "[lib] kind = \"reloadable\" is dev-only and cannot be built "
        "with --release"));
  }
  const bool windows_target = std::string_view(build.selected.os) == "windows";
  // RF2.b1: `[lib] header` (inside the package, project.cpp) ->
  // `--emit-header`.
  if (!library_kind.empty() && !entry.lib_header.empty()) {
    const auto abs_hdr = fs::absolute(entry.lib_header, ec);
    if (ec) {
      return std::unexpected(
          project::Error("PKG0002", "cannot resolve [lib] header path"));
    }
    header = abs_hdr.lexically_normal().string();
    if (const auto ok = publication.GuardMetadata(header, "C header"); !ok) {
      return ok;
    }
  }
  if (!build.checking) {
    if (task.destination.empty() && !library_kind.empty()) {
      const auto& stem = entry.lib_name.empty() ? entry.name : entry.lib_name;
      const bool shared =
          library_kind == "shared" || library_kind == "reloadable";
      task.destination = build.effective_build_root /
                         (build.profile_chain.empty()
                              ? (options.build.release ? "release" : "dev")
                              : build.profile_chain.front()) /
                         ((windows_target ? "" : "lib") + stem +
                          (windows_target ? (shared ? ".dll" : ".lib")
                                          : (shared ? ".so" : ".a")));
    } else if (task.destination.empty() && fuzz) {
      task.destination = build.effective_build_root /
                         (options.build.release ? "fuzz-release" : "fuzz-dev") /
                         (build.fuzz_directory + kExecutableSuffix);
    } else if (task.destination.empty()) {
      // H5.3a slice 2: a custom profile builds into its own directory.
      task.destination = build.effective_build_root /
                         (build.profile_chain.empty()
                              ? (options.build.release ? "release" : "dev")
                              : build.profile_chain.front()) /
                         (entry.name + kExecutableSuffix);
    }
    const auto abs_dest = fs::absolute(task.destination, ec);
    if (ec) {
      return std::unexpected(
          project::Error("PKG0002", "cannot resolve output path"));
    }
    task.destination = abs_dest.lexically_normal();
    // Default (and test) products under state dir: refuse a planted link there
    // before compiler creates, locks or replaces anything through it.
    const auto inside = task.destination.lexically_relative(build.root);
    if (!inside.empty() &&
        (*inside.begin() == ".agni" || *inside.begin() == ".crux")) {
      if (const auto ok = crux::TryRequireNoLinks(
              build.root, inside.parent_path(), "build output directory");
          !ok) {
        return std::unexpected(project::Error("PKG0002", ok.error()));
      }
    }
    if (const auto ok = publication.GuardMetadata(task.destination, "output");
        !ok) {
      return ok;
    }
    if (!task.destination.parent_path().empty()) {
      fs::create_directories(task.destination.parent_path(), ec);
      if (ec) {
        return std::unexpected(
            project::Error("PKG0002", "cannot create output directory: " +
                                          ec.message()));
      }
    }
  }
  return publication.Preflight(task.destination);
}

std::expected<void, project::Error> BuildPlan::ResolveProfile() {
  // H1.3a: the flag wins, else the root package's profile, else the profile
  // default: dev = full, release = none (D79, flipped at H1.4 once the budgets
  // held: D298).
  const auto& profiles =
      build.package_graph.packages.at(build.package_graph.entry);
  const auto& manifest_debug =
      options.build.release ? profiles.debug_release : profiles.debug_dev;
  debug_level = !options.build.debug.empty() ? options.build.debug
                : !manifest_debug.empty()    ? manifest_debug
                : options.build.release      ? "none"
                : build.command == "test"    ? "lines"
                                             : "full";
  // P2 a6 (D-P2.35): the same order for the optimization level: flag, else the
  // profile's opt-level, else dev 0 / release 2. The default forwards nothing
  // (the compiler command line stays as before a6); `check` never forwards it.
  const int manifest_opt = options.build.release ? profiles.opt_level_release
                                                 : profiles.opt_level_dev;
  default_opt = options.build.release ? 2 : 0;
  opt = !options.build.opt_level.empty() ? options.build.opt_level[0] - '0'
        : manifest_opt >= 0              ? manifest_opt
                                         : default_opt;
  const auto& manifest_lto =
      options.build.release ? profiles.lto_release : profiles.lto_dev;
  lto_mode = !options.build.lto.empty() ? options.build.lto
             : !manifest_lto.empty()    ? manifest_lto
                                        : "off";
  if (!build.checking && lto_mode == "thin" && !build.json && !options.quiet) {
    const std::lock_guard<std::mutex> lock(build.transport.verbose_mu);
    const crux::progress::Hold quiet_progress;
    std::cerr
        << "warning: lto \"thin\" runs full LTO (alias for \"full\" until true "
           "ThinLTO ships)\n";
  }
  effective_lto = ((lto_mode == "full" || lto_mode == "thin") && opt >= 1)
                      ? "full"
                      : std::string();
  // H1.5 slice 5c: the same order for the sanitizer set; default off. `check`
  // never forwards it (agni check: E0005), like a manifest debug level (D505).
  const auto& manifest_sanitize =
      options.build.release ? profiles.sanitize_release : profiles.sanitize_dev;
  sanitize_set = !options.build.sanitize.empty() ? options.build.sanitize
                                                 : manifest_sanitize;
  if (sanitize_set == "none" || build.checking) {
    sanitize_set.clear();
  }
  // Slice 5e (D518): `agni fuzz` = flag, else a fuzzer profile set, else
  // address,fuzzer; a profile fuzzer set never reaches build / run / test.
  const bool fuzzer_set = sanitize_set.find("fuzzer") != std::string::npos;
  if (fuzz && !fuzzer_set) {
    sanitize_set = "address,fuzzer";
  } else if (!fuzz && fuzzer_set) {
    return std::unexpected(project::Error(
        "PKG0001", "fuzzer sanitizer sets build only through `" +
                       std::string(crux::tool_name) + " fuzz MODULE::FN`"));
  }
  // The key the compiler derives for a fuzzer build (D516), for the in-process
  // no-op check.
  sanitize_key =
      fuzz ? sanitize_set + " target=" + build.fuzz_target : sanitize_set;
  if (task.kind != CompileKind::kProgram) {
    const std::string tag =
        task.kind == CompileKind::kBenchmarks ? "bench" : "test";
    sanitize_key += sanitize_key.empty() ? tag : " " + tag;
    // Modules nothing imports still run their tests/benches: the compiler loads
    // each as well.
    auto names = TestModuleNames(entry);
    if (!names) {
      return std::unexpected(names.error());
    }
    test_modules = std::move(*names);
    if (!test_modules.empty()) {
      std::string joined;
      for (const auto& name : test_modules) {
        joined += name + '\n';
      }
      sanitize_key += ":" + crux::fingerprint(joined).substr(0, 16);
    }
  }
  return {};
}

std::expected<void, project::Error> BuildPlan::ResolveLinks() {
  // R6a.8 (D988): every package's `[target.<selected>] libraries`, each name
  // once, go to the compiler as `--link-lib=`; the list keys objects, no-op
  // manifest and link (as the compiler keys it), so editing it rebuilds.
  // `check` links nothing. CI.2: project_links (resolved once below the graph,
  // before any compiler process) splits them into system names and confined
  // project library files.
  if (!build.checking) {
    link_libraries = build.project_links.system;
    for (const auto& library : build.cs_build.link_libraries) {
      if (std::find(link_libraries.begin(), link_libraries.end(), library) ==
          link_libraries.end()) {
        link_libraries.push_back(library);
      }
    }
    for (const auto& library : build.interop_libraries) {
      if (std::find(link_libraries.begin(), link_libraries.end(), library) ==
          link_libraries.end()) {
        link_libraries.push_back(library);
      }
    }
    if (link_libraries.size() > crux::max_link_libraries) {
      return std::unexpected(project::Error(
          "PKG0001", "the package graph names more than " +
                         std::to_string(crux::max_link_libraries) +
                         " libraries for target " + build.selected.name));
    }
    if (const auto key = crux::link_libraries_key(link_libraries);
        !key.empty()) {
      sanitize_key += (sanitize_key.empty() ? "" : " ") + key;
    }
  }
  if (!build.checking) {
    for (const auto& archive : build.cs_build.archives) {
      link_archives.push_back(archive.string());
    }
    // CI.2 (D-CI2-1): a project library goes on the link line as its canonical
    // path, the file resolve_link_inputs confined and digested; the compiler
    // keys its bytes (link identity + no-op manifest), so a rebuilt library
    // relinks.
    for (const auto& library : build.project_links.files) {
      link_archives.push_back(library.file.string());
    }
    for (const auto& archive : build.interop_archives) {
      const std::string s = archive.string();
      if (std::find(link_archives.begin(), link_archives.end(), s) ==
          link_archives.end()) {
        link_archives.push_back(s);
      }
    }
    if (link_archives.size() > crux::max_link_archives) {
      return std::unexpected(project::Error(
          "PKG0001", "more than " + std::to_string(crux::max_link_archives) +
                         " [c-source] archives and project libraries to link"));
    }
  }
  // H5.2 (D-H5.3): the root package's `[target.<selected>] cpu` / `features`
  // only.
  for (const auto& [id, package] : build.package_graph.packages) {
    const bool root_pkg = id == build.package_graph.entry;
    if (!root_pkg &&
        (!package.cpus.empty() || !package.target_features.empty())) {
      return std::unexpected(project::Error(
          "PKG0001", "[target.*] cpu / features are root package only; "
                         "dependency " +
                         package.name + " sets them"));
    }
    if (const auto found = package.cpus.find(build.selected.name);
        root_pkg && found != package.cpus.end()) {
      cpu = found->second;
    }
    if (const auto found = package.target_features.find(build.selected.name);
        root_pkg && found != package.target_features.end()) {
      target_features = found->second;
    }
  }
  // H5.2: the driver and compiler share CPU and feature keys (H5.3a slice 2:
  // profiles + features travel in the plan, keyed per unit by
  // condition_inputs).
  if (const auto key = crux::target_config_key(
          crux::build_config(build.selected, {}, options.build.release, {}, {},
                             false, cpu, target_features));
      !key.empty()) {
    sanitize_key += (sanitize_key.empty() ? "" : " ") + key;
  }
  // RF2.a2: use the standalone `--lib` cache key (its side products:
  // library_products_missing).
  if (!library_kind.empty()) {
    sanitize_key += (sanitize_key.empty() ? "" : " ") +
                    crux::library_key(library_kind, header);
  }
  return {};
}
std::optional<InProcessHit> BuildPlan::CheckCachedBuild(
    const std::string& option, const std::string& backend_key) {
  noop_missed = false;
  noop_explain.clear();
  if (crux::TryEnvironmentValue("AGNI_INTERNAL_NOOP")
          .value_or(std::nullopt) == std::optional<std::string>("spawn")) {
    return std::nullopt;
  }
  crux::NoopRequest request;
  request.toolchain =
      crux::noop_toolchain(build.transport.compiler, crux::kCompilerBuildId);
  // As the compiler derives them from `build <entry> --source-plan P
  // --cache-root C -o D`.
  std::error_code ec;
  const auto abs_entry = fs::absolute(entry.entry, ec);
  if (ec) {
    return std::nullopt;
  }
  request.source_path = abs_entry.lexically_normal().string();
  request.module_root = fs::path(request.source_path).parent_path();
  const auto abs_output = fs::absolute(task.destination, ec);
  if (ec) {
    return std::nullopt;
  }
  request.requested_output = abs_output.lexically_normal();
  request.cache_root = cache_root;
  request.timings_path = report_path;
  crux::Source diagnostics{"<source plan>", "", {}};
  std::unique_ptr<crux::SourcePlan> plan;
  // Wave R6b: remove once read_source_plan eliminates Stop
  try {
    plan = crux::read_source_plan(diagnostics, "inputs.toml", &plan_text);
  } catch (const crux::Stop&) {
    return std::nullopt;
  }
  request.source_plan = plan.get();
  request.target = &build.selected;
  request.option = option;
  request.debug = debug_level;
  request.sanitize = sanitize_key;
  request.library = library_kind;
  request.header = header;
  request.link_archives = link_archives;
  // C++ linkage has its own manifest field. The compiler omits it from
  // the sanitizer key used to locate the manifest and runtime sidecar.
  request.link_cpp = build.cs_build.used_cpp;
  request.lto = effective_lto;
  request.backend = backend_key;
  request.dev_shared_deps = effective_dev_shared_deps;
  const auto& jobs = options.build.jobs;
  const auto& borrow_scale = options.build.borrow_scale;
  request.jobs = jobs.empty() ? 0 : Agni::ParseCount(jobs).value_or(0);
  if (!borrow_scale.empty()) {
    const auto scale = Agni::ParseCount(borrow_scale);
    if (!scale) {
      return std::nullopt;
    }
    request.borrow_work_scale = *scale;
  }
  if (!crux::noop_allowed(request)) {
    return std::nullopt;
  }
  crux::Timings timings;
  timings.origin =
      build.transport
          .started;  // P2 a0: a hit's total_ms covers the driver too
  std::optional<crux::Digest> secret;
  std::optional<crux::BoundedRead> entry_read;
  const auto hit =
      crux::check_noop(request, timings, secret, entry_read,
                       options.build.explain_cache ? &noop_explain : nullptr);
  if (!hit) {
    noop_missed = true;
    return std::nullopt;
  }
  if (!report_path.empty()) {
    if (const auto written = crux::TryWriteWholeFile(
            report_path, timings.json(crux::native_tools::IsLlvmMapped()));
        !written) {
      return std::nullopt;
    }
  }
  auto [out, err] = crux::noop_hit_report(
      request, build.json, build.selected.name, hit->output,
      options.diagnostics.value_or(crux::DiagnosticVersion::v11));
  if (options.build.explain_cache && !noop_explain.empty()) {
    err += noop_explain;
  }
#ifdef _WIN32
  // The compiler writes its report through text-mode stdout / stderr:
  // captured, lines end CRLF.
  for (auto* text : {&out, &err}) {
    std::string translated;
    for (char c : *text) {
      if (c == '\n') {
        translated += '\r';
      }
      translated += c;
    }
    *text = std::move(translated);
  }
#endif
  return InProcessHit{{0, std::move(out), std::move(err)}, hit->output};
}

std::expected<void, project::Error> BuildPlan::ProbeCache(CompileResult& out) {
  // D70: the no-op check the compiler would run first, run here: a hit spawns
  // no compiler. RF2.d.5: a gated build never takes the fast path (the compiler
  // refuses it too): the previous, ungated build never ran the gate.
  const bool panic_gated =
      task.kind == CompileKind::kProgram && !fuzz &&
      !(options.build.deny_panic_from.empty() ? entry.lib_deny_panic_from
                                              : options.build.deny_panic_from)
           .empty();
  if (options.verbose && !build.json) {
    const std::lock_guard<std::mutex> lock(build.transport.verbose_mu);
    const crux::progress::Hold quiet_progress;
    const auto& effective_profile =
        build.profile_chain.empty()
            ? std::string(options.build.release ? "release" : "dev")
            : build.profile_chain.front();
    std::cerr << '[' << crux::tool_name << "] target=" << build.selected.name
              << " profile=" << effective_profile << " opt=" << opt
              << " debug=" << debug_level << " lto=" << lto_mode << '\n';
  }
  auto phase_start = std::chrono::steady_clock::now();
  const std::string effective_backend_arg =
      !options.build.backend.empty() ? options.build.backend
                                     : crux::backend_from_environment();
  if (effective_backend_arg != "auto" && effective_backend_arg != "fast" &&
      effective_backend_arg != "llvm") {
    return std::unexpected(
        project::Error("PKG0001", "--backend takes auto, fast or llvm"));
  }
  const std::string effective_backend_key = crux::resolve_backend_key(
      effective_backend_arg, crux::opt_option(opt), debug_level,
      !sanitize_set.empty(), library_kind, build.selected, false);
  effective_dev_shared_deps = crux::resolve_dev_shared_deps(
      options.build.dev_shared_deps_flag, opt, library_kind, sanitize_set,
      options.build.no_incremental, options.build.verify_incremental,
      build.selected);
  if (!build.checking && !build.strict_build && !panic_gated &&
      !options.build.no_incremental && !options.build.verify_incremental &&
      crux::compiler_has_identity(build.transport.compiler,
                                  crux::kCompilerBuildId)) {
    if (auto hit =
            CheckCachedBuild(crux::opt_option(opt), effective_backend_key);
        hit && crux::compiler_has_identity(build.transport.compiler,
                                           crux::kCompilerBuildId)) {
      out.compiler = std::move(hit->output);
      out.phases.push_back(
          {"input_manifest", ElapsedMilliseconds(phase_start), true});
      task.destination = hit->executable;
      if (options.verbose && !build.json) {
        const std::lock_guard<std::mutex> lock(build.transport.verbose_mu);
        const crux::progress::Hold quiet_progress;
        std::cerr << '[' << crux::tool_name
                  << "] cache hit (no-op): " << task.destination.string()
                  << '\n';
      }
    }
  } else if (options.build.explain_cache && !build.checking) {
    noop_explain =
        options.build.no_incremental
            ? "[cache] noop skipped: --no-incremental\n"
            : "[cache] noop skipped: fast path disabled by build options\n";
  }
  return {};
}

std::expected<void, project::Error> BuildPlan::InvokeCompiler(
    CompileResult& out) {
  auto plan = PlanFile::Create(plan_text);
  if (!plan) {
    return std::unexpected(plan.error());
  }
  std::optional<PlanFile> module_list;
  std::vector<std::string> command{build.transport.compiler.string(),
                                   build.checking ? "check" : "build",
                                   entry.entry.string(),
                                   "--source-plan",
                                   plan->Path().string(),
                                   "--cache-root",
                                   cache_root.string(),
                                   "--target",
                                   build.selected.name};
  if (build.json) {
    command.insert(command.end(), {"--format", "json"});
    if (options.diagnostics) {
      command.insert(
          command.end(),
          {"--diagnostics-version",
           *options.diagnostics == crux::DiagnosticVersion::v12 ? "1.2"
                                                                : "1.1"});
    }
  }
  if (build.strict_build) {
    command.push_back("--strict-build");
  }
  if (build.checking && options.check.lint_check) {
    command.push_back("--lint");
  }
  if (build.checking && options.check.deny_warnings) {
    command.push_back("--deny-warnings");
  }
  if (build.checking && options.check.doc_check) {
    command.push_back("--doc-check");
  }
  if (options.verbose && !build.json) {
    command.push_back("--verbose");
  }
  if (options.build.release) {
    command.push_back("--release");
  }
  if (opt != default_opt && !build.checking) {
    command.push_back("--opt-level=" + std::to_string(opt));
  }
  if (!effective_lto.empty() && !build.checking) {
    command.push_back("--lto=" + effective_lto);
  }
  if (!options.build.backend.empty() && !build.checking) {
    command.push_back("--backend=" + options.build.backend);
  }
  if (options.build.dev_shared_deps_flag.has_value() && !build.checking) {
    command.push_back(*options.build.dev_shared_deps_flag
                          ? "--dev-shared-deps"
                          : "--no-dev-shared-deps");
  }
  if (!cpu.empty()) {
    command.push_back("--cpu=" + cpu);  // H5.2
  }
  for (const auto& change : target_features) {
    command.push_back("--target-feature=" + change);
  }
  // Debug off forwards nothing: the compiler command line stays as before H1.3.
  // The option gate rejects `check --debug`, but a manifest `[profile.dev]
  // debug` still reaches this branch on `agni check`, which rejects --debug
  // (E0005).
  if (debug_level != "none" && !build.checking) {
    command.push_back("--debug=" + debug_level);
  }
  // Sanitize off forwards nothing (the compiler command line stays as before
  // 5c).
  if (!sanitize_set.empty()) {
    command.push_back("--sanitize=" + sanitize_set);
  }
  for (const auto& library : link_libraries) {
    command.push_back("--link-lib=" + library);  // R6a.8
  }
  for (const auto& archive : link_archives) {
    command.push_back("--link-archive=" + archive);  // VG G3a
  }
  if (!build.checking && build.cs_build.used_cpp) {
    command.push_back("--link-cpp");  // VG G3b
  }
  if (fuzz) {
    command.push_back("--fuzz-target=" + build.fuzz_target);
  }
  // RF2.d.5 (F-040): the panic gate, flags first, else the root's [lib] fields.
  if (task.kind == CompileKind::kProgram && !fuzz) {
    const bool flags = !options.build.deny_panic_from.empty();
    const auto& entries =
        flags ? options.build.deny_panic_from : entry.lib_deny_panic_from;
    if (!entries.empty()) {
      std::string listed;
      for (const auto& symbol : entries) {
        listed += (listed.empty() ? "" : ",") + symbol;
      }
      command.push_back("--deny-panic-from=" + listed);
      const auto& allowlist =
          flags ? options.build.panic_allowlist : entry.lib_panic_allowlist;
      if (!allowlist.empty()) {
        command.push_back("--panic-allowlist=" + allowlist.string());
      }
    }
  }
  if (!library_kind.empty()) {
    command.insert(command.end(), {"--lib", library_kind});  // RF2.a2
    if (!header.empty()) {
      command.insert(command.end(), {"--emit-header", header});  // RF2.b1
    }
  }
  if (task.kind != CompileKind::kProgram) {
    command.push_back(task.kind == CompileKind::kBenchmarks ? "--bench"
                                                            : "--test");
    if (!test_modules.empty()) {
      std::string listed;
      for (const auto& name : test_modules) {
        listed += name + '\n';
      }
      auto list_file = PlanFile::Create(listed);
      if (!list_file) {
        return std::unexpected(list_file.error());
      }
      module_list.emplace(std::move(*list_file));
      command.insert(command.end(),
                     {"--test-modules", module_list->Path().string()});
    }
  }
  if (!report_path.empty()) {
    command.insert(command.end(), {"--timings", report_path.string()});
  }
  if (!options.build.error_limit.empty()) {
    command.insert(command.end(), {"--error-limit", options.build.error_limit});
  }
  if (!options.build.borrow_scale.empty()) {
    command.insert(command.end(),
                   {"--borrow-work-scale", options.build.borrow_scale});
  }
  if (options.build.no_incremental && !build.checking) {
    command.push_back("--no-incremental");
  }
  if (options.build.explain_cache && !build.checking) {
    command.push_back("--explain-cache");
  }
  if (options.build.verify_incremental && !build.checking) {
    command.push_back("--verify-incremental");
  }
  if (!options.build.jobs.empty() && !build.checking) {
    command.insert(command.end(), {"-j", options.build.jobs});
  }
  if (!options.priority_flag.empty()) {
    command.push_back("--priority=" + options.priority_flag);
  }
  return build.transport.Execute(
      {.arguments = std::move(command),
       .destination = task.destination,
       .checking = build.checking,
       .timings = !report_path.empty(),
       .noop_missed = noop_missed,
       .noop_explain = std::move(noop_explain),
       .suppress_tty_progress = task.suppress_tty_progress,
       .daemon_pool_slot = task.daemon_pool_slot},
      out);
}

std::expected<void, project::Error> BuildPlan::PublishAndRun(
    CompileResult& out) const {
  if (out.compiler->exit_code) {
    out.exit_code = out.compiler->exit_code;
    return {};
  }
  if (const auto ok = publication.Publish(
          task.destination, header,
          {entry.entry, cache_root, opt, sanitize_key, effective_lto,
           effective_dev_shared_deps},
          out.copied_artifacts);
      !ok) {
    return ok;
  }
  if (task.kind != CompileKind::kProgram || task.skip_run) {
    out.exit_code = 0;
    return {};  // L3 / G1b / test-bundle: caller drives the binary
  }
  const ProgramRun run{build.command,    build.json,
                       task.destination, options.program_arguments,
                       build.root,       build.fuzz_directory};
  const auto code = run.Execute(out);
  if (!code) {
    return std::unexpected(code.error());
  }
  return {};
}
}  // namespace

std::expected<CompileResult, project::Error> ProjectBuild::Compile(
    CompileTask task) const {
  BuildPlan plan(*this, std::move(task));
  if (const auto ok = plan.Prepare(); !ok) {
    return std::unexpected(ok.error());
  }
  CompileResult out;
  if (const auto ok = plan.ProbeCache(out); !ok) {
    return std::unexpected(ok.error());
  }
  if (!out.compiler) {
    if (const auto ok = plan.InvokeCompiler(out); !ok) {
      return std::unexpected(ok.error());
    }
  }
  if (const auto ok = plan.PublishAndRun(out); !ok) {
    return std::unexpected(ok.error());
  }
  return out;
}

std::expected<int, project::Error> ProjectBuild::CompilePrimary(
    ProjectReport& report, const project::FeatureSets& features,
    fs::path destination, CompileKind kind) const {
  auto local = Compile({.graph = package_graph,
                        .active_features = features,
                        .destination = std::move(destination),
                        .kind = kind});
  if (!local) {
    return std::unexpected(local.error());
  }
  report.compiler = std::move(local->compiler);
  report.program = std::move(local->program);
  report.phases.insert(report.phases.end(),
                       std::make_move_iterator(local->phases.begin()),
                       std::make_move_iterator(local->phases.end()));
  if (command == "build" || command == "run") {
    report.copied_artifacts = std::move(local->copied_artifacts);
  }
  return local->exit_code;
}
}  // namespace crux::cli
