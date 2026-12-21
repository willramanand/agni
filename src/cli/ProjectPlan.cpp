#include "cli/ProjectPlan.hpp"

#include <chrono>
#include <expected>
#include <filesystem>
#include <iostream>
#include <optional>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "c_source.hpp"
#include "cli/CInterop.hpp"
#include "cli/CompilerInputs.hpp"
#include "cli/ManifestBindings.hpp"
#include "cli/ProjectOptions.hpp"
#include "cli/ProjectReport.hpp"
#include "cli/TestInputs.hpp"
#include "git_source.hpp"
#include "integrations/veyl/ProjectBuild.hpp"
#include "lint_policy.hpp"
#include "package/CImports.hpp"
#include "package/CInputs.hpp"
#include "package/CSourceLock.hpp"
#include "package/Discovery.hpp"
#include "package/Error.hpp"
#include "package/Features.hpp"
#include "package/LinkInputs.hpp"
#include "package/Resolve.hpp"
#include "platform/Environment.hpp"
#include "platform/Files.hpp"
#include "support/GeneratedSourceTree.hpp"
#include "support/ToolName.hpp"
#include "target.hpp"

namespace Agni::cli {
namespace cp = Agni::Project;
namespace fs = std::filesystem;

std::expected<ProjectPlan, cp::Error> ProjectPlan::Create(
    ProjectOptions& options, ProjectReport& report,
    const fs::path& custom_cache_root, bool check_or_lint) {
  ProjectPlan plan;
  fs::path logical_root;
  auto root_res = cp::TryDiscover(options.manifest, &logical_root);
  if (!root_res) {
    return std::unexpected(root_res.error());
  }
  plan.root = std::move(*root_res);
  const bool prepare = report.command == "fetch" || report.command == "build" ||
                       report.command == "run" || report.command == "test" ||
                       report.command == "bench" || report.command == "fuzz" ||
                       options.vendor;
  // D-B20: a workspace root without [package] only fetches (the lock of every
  // member); refused before resolve, which would write agni.lock first.
  const auto virtual_ws_res = cp::TryVirtualWorkspaceRoot(plan.root);
  if (!virtual_ws_res) {
    return std::unexpected(virtual_ws_res.error());
  }
  const bool virtual_ws = *virtual_ws_res;
  if (report.command != "fetch" && virtual_ws) {
    return std::unexpected(cp::Error(
        "PKG0001", report.command +
                       " needs a package; run it in a workspace member "
                       "(--manifest-path MEMBER/" +
                       std::string("agni.toml") + ")"));
  }
  if (const auto ok = plan.Resolve(options, report, prepare, logical_root);
      !ok) {
    return std::unexpected(ok.error());
  }
  if (report.command == "fetch") {
    const auto cs_fetch = cp::prepare_c_sources(
        *report.graph, plan.feature_sets, *report.target,
        plan.profile_chain.empty() ? (options.build.release ? "release" : "dev")
                                   : plan.profile_chain.front(),
        options.build.release ? 2 : 0, options.build.release ? "none" : "full",
        report.offline ? cp::GitFetch::offline : cp::GitFetch::allowed, false);
    if (!cs_fetch) {
      return std::unexpected(cs_fetch.error());
    }
    if (const auto ok = cp::TryRecordCSourceLock(plan.root, cs_fetch->lock_rows,
                                                 report.locked);
        !ok) {
      return std::unexpected(ok.error());
    }
    return plan;
  }
  for (const auto& [id, package] : report.graph->m_Packages) {
    if (id != report.graph->m_Entry &&
        (!package.m_BuildDir.empty() || !package.m_CopyTo.empty())) {
      return std::unexpected(
          cp::Error("PKG0001", "[build] is root package only; dependency " +
                                   package.m_Name + " sets it"));
    }
  }
  const auto& entry_build_pkg = report.graph->m_Packages.at(report.graph->m_Entry);
  plan.effective_build_root = Agni::cli::ResolveBuildRoot(
      plan.root, options.build.build_dir,
      entry_build_pkg.m_BuildDirPath.empty()
          ? std::nullopt
          : std::optional<fs::path>(entry_build_pkg.m_BuildDirPath));
  if (!options.build.copy_to.empty()) {
    std::error_code ec;
    const auto abs_copy = fs::absolute(options.build.copy_to, ec);
    if (ec) {
      return std::unexpected(
          cp::Error("PKG0002", "cannot resolve --copy-to path"));
    }
    plan.effective_copy_to = abs_copy.lexically_normal();
  } else {
    plan.effective_copy_to = entry_build_pkg.m_CopyToPath;
  }
  if (report.command == "plan") {
    return plan;
  }
  if (const auto ok =
          plan.PrepareSources(options, report, custom_cache_root, prepare);
      !ok) {
    return std::unexpected(ok.error());
  }
  if (const auto ok =
          plan.PrepareBindings(options, report, prepare, check_or_lint);
      !ok) {
    return std::unexpected(ok.error());
  }
  if (options.vendor) {
    return plan;
  }
  if (const auto ok = plan.PrepareCompilation(options, report); !ok) {
    return std::unexpected(ok.error());
  }
  if (prepare && !plan.library_build) {
    if (const auto ok = plan.ResolveLinks(report, custom_cache_root); !ok) {
      return std::unexpected(ok.error());
    }
  }
  plan.action = ProjectAction::kCompile;
  return plan;
}

std::expected<void, cp::Error> ProjectPlan::Resolve(
    ProjectOptions& options, ProjectReport& report, bool prepare,
    const fs::path& logical_root) {
  auto start = std::chrono::steady_clock::now();
  auto graph_res =
      cp::TryResolve(root, report.locked, prepare, report.offline, logical_root);
  if (!graph_res) {
    return std::unexpected(graph_res.error());
  }
  report.graph = std::move(*graph_res);
  // H5.3a: the root package's profile chain (custom profiles inherit dev /
  // release, D-H5.7) and every package's feature set (slice 2: dependents'
  // requests + the CLI's root choice, closed over [features] entries); both
  // reach the compiler in plan v2.
  {
    const auto& own = report.graph->m_Packages.at(report.graph->m_Entry);
    if (!options.build.profile.empty() && options.build.profile != "dev" &&
        options.build.profile != "release") {
      const auto found = own.m_ProfileInherits.find(options.build.profile);
      if (found == own.m_ProfileInherits.end()) {
        return std::unexpected(cp::Error(
            "PKG0001", "--profile names no profile of the root package"));
      }
      options.build.release = found->second == "release";
      profile_chain = {options.build.profile, found->second};
    }
    auto features_res = cp::TryResolveFeatures(
        *report.graph,
        {options.build.requested_features, !options.build.no_default_features,
         options.build.all_features});
    if (!features_res) {
      return std::unexpected(features_res.error());
    }
    feature_sets = std::move(*features_res);
  }
  report.phases.push_back({report.graph->m_ReusedLock ? "locked_graph_validation"
                                                     : "local_resolution",
                           Agni::cli::ElapsedMilliseconds(start),
                           report.graph->m_ReusedLock});
  return {};
}

std::expected<void, cp::Error> ProjectPlan::PrepareSources(
    const ProjectOptions& options, const ProjectReport& report,
    const fs::path& custom_cache_root, bool prepare) {
  // VG G3a (PK.2): prepare active [c-source.*] entries across the package
  // graph.
  const auto& cs_entry_pkg = report.graph->m_Packages.at(report.graph->m_Entry);
  const int cs_manifest_opt = options.build.release
                                  ? cs_entry_pkg.m_OptLevelRelease
                                  : cs_entry_pkg.m_OptLevelDev;
  const int cs_opt = !options.build.opt_level.empty()
                         ? (options.build.opt_level[0] - '0')
                     : cs_manifest_opt >= 0 ? cs_manifest_opt
                                            : (options.build.release ? 2 : 0);
  const auto& cs_manifest_dbg = options.build.release
                                    ? cs_entry_pkg.m_DebugRelease
                                    : cs_entry_pkg.m_DebugDev;
  const std::string cs_dbg = !options.build.debug.empty() ? options.build.debug
                             : !cs_manifest_dbg.empty()   ? cs_manifest_dbg
                             : options.build.release      ? "none"
                                                          : "full";
  auto cs_res = cp::prepare_c_sources(
      *report.graph, feature_sets, *report.target,
      profile_chain.empty() ? (options.build.release ? "release" : "dev")
                            : profile_chain.front(),
      cs_opt, cs_dbg,
      !prepare         ? cp::GitFetch::unprepared
      : report.offline ? cp::GitFetch::offline
                       : cp::GitFetch::allowed,
      prepare, custom_cache_root.empty() ? nullptr : &custom_cache_root);
  if (!cs_res) {
    return std::unexpected(cs_res.error());
  }
  cs_build = std::move(*cs_res);
  if (prepare || !cs_build.lock_rows.empty()) {
    if (const auto ok =
            cp::TryRecordCSourceLock(root, cs_build.lock_rows, report.locked);
        !ok) {
      return std::unexpected(ok.error());
    }
  }
  return {};
}

std::expected<void, cp::Error> ProjectPlan::PrepareBindings(
    const ProjectOptions& options, ProjectReport& report, bool prepare,
    bool check_or_lint) {
  // G0.3 Phase 2A: prepare `[c-interop]` headers + source-scanned `import c` /
  // `@import_c` across check (unless --locked), build, run, test, bench, fuzz,
  // and vendor.
  std::vector<fs::path> interop_test_files;
  if (report.command == "test" ||
      (check_or_lint &&
       (options.check.check_tests || options.check.lint_check)) ||
      (report.command == "fix" && options.check.check_tests)) {
    interop_test_files = CollectTestPrograms(root);
  }
  const auto exe_path = Agni::TryExecutablePath();
  if (!exe_path) {
    return std::unexpected(cp::Error("PKG0002", exe_path.error()));
  }
  const auto exe_dir = exe_path->parent_path();
  const bool allow_interop_generate =
      prepare || (check_or_lint && !report.locked);
  const std::vector<std::string> eff_profile_chain =
      profile_chain.empty()
          ? std::vector<std::string>{options.build.release ? "release" : "dev"}
          : profile_chain;
  const CInteropRequest interop{
      .graph = *report.graph,
      .target = *report.target,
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
  auto interop_build = interop.Prepare();
  if (!interop_build) {
    return std::unexpected(interop_build.error());
  }
  std::vector<cp::CImport> combined_synthetic_imports =
      cs_build.synthetic_c_imports;
  combined_synthetic_imports.insert(combined_synthetic_imports.end(),
                                    interop_build->entry_c_imports.begin(),
                                    interop_build->entry_c_imports.end());
  // R6a.9e: build / run / test / fuzz run bind-c for each `[c-import.*]` (its
  // manifest cache makes an unchanged header a no-op that never loads
  // libclang); check / doc only read the cache.
  const ManifestBindings bindings{
      .package = report.graph->m_Packages.at(report.graph->m_Entry),
      .target = *report.target,
      .extra_known_names = interop_build->lock_names,
  };
  if (prepare) {
    if (const auto ok = bindings.Generate(report.locked, options.vendor,
                                          cs_build.synthetic_c_imports);
        !ok) {
      return ok;
    }
  } else if (report.locked) {
    if (const auto ok = bindings.CheckLock(); !ok) {
      return ok;
    }
  }
  if ((prepare || report.locked) && !interop_build->lock_rows.empty()) {
    const auto& root_for_lock = report.graph->m_Packages.at(report.graph->m_Entry);
    const auto all_lock_rows = cp::TryReadCImportLock(root);
    if (!all_lock_rows) {
      return std::unexpected(all_lock_rows.error());
    }
    std::vector<cp::CImportLock> target_rows;
    for (const auto& r : *all_lock_rows) {
      if (r.m_Target == report.target->name &&
          root_for_lock.m_CImports.contains(r.m_Name)) {
        target_rows.push_back(r);
      }
    }
    for (const auto& r : interop_build->lock_rows) {
      target_rows.push_back(r);
    }
    if (const auto ok = cp::TryRecordCImportLock(
            root, root_for_lock, report.target->name, target_rows,
            report.locked, interop_build->lock_names);
        !ok) {
      return std::unexpected(ok.error());
    }
  }
  if (options.vendor) {
    return {};
  }
  if (const auto ok = cp::TryAttachCImports(*report.graph,
                                            combined_synthetic_imports,
                                            interop_build->per_pkg_c_imports);
      !ok) {
    return std::unexpected(ok.error());
  }
  interop_libraries = std::move(interop_build->link_libraries);
  interop_archives = std::move(interop_build->link_archives);
  return {};
}

std::expected<void, cp::Error> ProjectPlan::PrepareCompilation(
    const ProjectOptions& options, ProjectReport& report) {
  if (report.graph->m_ProjectInputs.contains(report.graph->m_Entry)) {
    const auto began = std::chrono::steady_clock::now();
    auto prep_res = cp::TryPrepareProjectInputs(
        *report.graph, options.build.release, report.target->name);
    if (!prep_res) {
      return std::unexpected(prep_res.error());
    }
    integration = std::move(*prep_res);
    report.phases.push_back({integration->m_Phase,
                             Agni::cli::ElapsedMilliseconds(began),
                             integration->m_Cached});
  }
  auto compiler_res = Agni::TryExecutablePath();
  if (!compiler_res) {
    return std::unexpected(cp::Error("PKG0002", compiler_res.error()));
  }
  compiler = std::move(*compiler_res);
  std::error_code ec;
  if (report.command == "build" &&
      (fs::exists(fs::symlink_status(root / "agni-lint.toml", ec)) ||
       (report.graph->m_Root != root &&
        fs::exists(
            fs::symlink_status(report.graph->m_Root / "agni-lint.toml", ec))))) {
    Agni::LintResolver resolver({}, Agni::Project::k_GeneratedSourceTree);
    const auto policy = resolver.try_resolve(root / "agni.toml");
    if (!policy) {
      return std::unexpected(
          cp::Error("PKG0001", "invalid lint policy: " + policy.error()));
    }
    strict_build = (*policy)->build_checks();
  }
  // RF1.h (F-002, D-B6): a library package (entry `lib.agni`, the `agni new
  // --lib` layout) has no `main`, so `build` checks it (no executable) instead
  // of failing E0107. RF2.a2 (history.md#library-output): a `[lib]` table makes
  // `build` link that library instead.
  const auto& root_package = report.graph->m_Packages.at(report.graph->m_Entry);
  const std::string& lib_kind = root_package.m_LibKind;
  if (!lib_kind.empty() &&
      (report.command == "run" || report.command == "fuzz")) {
    return std::unexpected(
        cp::Error("PKG0001", "a [lib] package builds a library: " +
                                 std::string(Agni::k_ToolName) + " " +
                                 report.command + " has nothing to run"));
  }
  library_build = report.command == "build" && lib_kind.empty() &&
                  root_package.m_Entry.stem() == "lib";
  if (library_build &&
      (!options.build.output.empty() || !options.build.timings.empty() ||
       !options.build.copy_to.empty())) {
    return std::unexpected(cp::Error(
        "PKG0001",
        "a library package builds no executable (build checks it): "
        "-o / --timings / --copy-to do not apply"));
  }
  return {};
}

std::expected<void, cp::Error> ProjectPlan::ResolveLinks(
    const ProjectReport& report, const fs::path& custom_cache_root) {
  // CI.2 (project-link-inputs.md): every package's `[target.<selected>]
  // libraries`, split into system names and project library files found in its
  // own confined `library-dirs`; resolved once, before any compiler process
  // starts (PKG0001 spawns none), and the files' digests recorded in / checked
  // against the lock. Commands that link only: check / fetch / a library
  // package's check never read link inputs.
  const bool custom_cache = !custom_cache_root.empty();
  const auto links_state_dir = std::string(".agni");
  if (!custom_cache) {
    if (const auto ok = Agni::TryRequireNoLinks(
            root, fs::path(links_state_dir) / "compiler", "cache directory");
        !ok) {
      return std::unexpected(cp::Error("PKG0002", ok.error()));
    }
  }
  auto links_res = cp::TryResolveLinkInputs(
      *report.graph, *report.target,
      custom_cache ? custom_cache_root
                   : (root / links_state_dir / "compiler"));
  if (!links_res) {
    return std::unexpected(links_res.error());
  }
  project_links = std::move(*links_res);
  if (const auto ok = cp::TryRecordLinkLibraryLock(
          root, *report.graph, report.target->name, project_links.m_Files,
          report.locked);
      !ok) {
    return std::unexpected(ok.error());
  }
  for (const auto& linked : project_links.m_Files) {
    if (linked.m_DynamicCrt) {
      // D-CI2-5: lld-link takes both CRTs without an error; say so, once.
      std::cerr << "warning: [target." << report.target->name << "] libraries "
                << linked.m_Name
                << " was built for the dynamic C runtime (/MD, msvcrt) but "
                   "programs link the static one (/MT, libcmt); the executable "
                   "would carry both. Rebuild it /MT (Rust: -C "
                   "target-feature=+crt-static)\n";
    }
  }
  return {};
}
}  // namespace Agni::cli
