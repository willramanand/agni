#include "modules/discovery.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "analysis/module_admission.h"
#include "diagnostics/recovery.h"
#include "diagnostics/stop.h"
#include "model/ast.h"
#include "model/declarations.h"
#include "model/module.h"
#include "model/program.h"
#include "model/unit.h"
#include "modules/load_observer.h"
#include "modules/InputLog.hpp"
#include "modules/loader.h"
#include "modules/snapshot_provider.h"
#include "modules/source_provider.h"
#include "source/body_skips.h"
#include "source/filesystem_probe.h"
#include "source/input_probe.h"
#include "source/package_plan.h"
#include "source/shipped_std.h"
#include "source/source_file.h"
#include "syntax/parser.h"
#include "syntax/selection.h"
#include "target.hpp"

namespace crux::modules_internal {

ModuleLoader::~ModuleLoader() {
  for (const auto& [path, parsed] : prefetched_) {
    ReleaseSource(*parsed.source);
  }
}

ModuleLoader::ModuleLoader(Source& entry, Module module, const fs::path& root,
                           const SourcePlan* plan, const BuildConfig& build,
                           const ModuleReuse& callbacks, LoadObserver& reports,
                           SnapshotProvider& session,
                           const DiscoveryInputs& inputs)
    : entry_(entry),
      source_plan_(plan),
      reuse_(callbacks),
      observer_(reports),
      sources_(inputs.sources),
      body_skips_(inputs.skips),
      snapshots_(session),
      decl_only_std_(inputs.decl_only_std),
      partial_(inputs.keep_partial) {
  std::error_code root_ec;
  root_ = fs::canonical(root, root_ec);
  if (root_ec) {
    entry.fail("E0002",
               "cannot access module root '" + root.string() +
                   "': " + root_ec.message(),
               {0, 0});
  }
  program_.build = build;
  program_.target = build.target;
  RecordProbe(program_.inputs_log, InputProbe::Canonical, root, ProbePathBytes(this->root_));
  auto unit = std::make_unique<Unit>();
  unit->source = &entry;
  unit->module = std::move(module);
  std::optional<BuildConfig> package_build;
  SelectTarget(
      entry, unit->module,
      program_.build.for_package(
          plan ? plan->entry_package : std::string_view{}, package_build),
      unit->inactive_spans);
  unit->shipped_std = ShippedStdEntry(unit->module.name);
  RefuseStdOnly(*unit);
  if (source_plan_) {
    const auto& package =
        source_plan_->packages.at(source_plan_->entry_package);
    if (package.entry.empty() || !EntryFile(package.entry) ||
        !EquivalentFiles(package.entry, fs::path(entry.path))) {
      entry.fail(
          "E0005",
          "source input does not match the explicitly resolved entry package",
          {0, 0});
    }
    unit->package_id = source_plan_->entry_package;
    unit->module.name = unit->package_id + '.' + unit->module.name;
    names_[unit->package_id + "#entry"] = 0;
  }
  names_[unit->module.name] = 0;
  program_.units.push_back(std::move(unit));

  // Preserve admission before session initialization. No snapshot or worker
  // should see an entry that failed target selection or root validation.
  snapshots_.Start();
  root_pkg_label_override_ = std::string(inputs.label_override);
}

std::string ModuleLoader::RuntimePath(const Unit& unit) {
  fs::path base = root_;
  std::string prefix;
  if (source_plan_) {
    base = source_plan_->packages.at(unit.package_id).source_root;
    if (unit.package_id != source_plan_->entry_package) {
      prefix = source_plan_->packages.at(unit.package_id).label + '/';
    } else if (!root_pkg_label_override_.empty()) {
      prefix = root_pkg_label_override_ + '/';
    }
  } else if (!root_pkg_label_override_.empty()) {
    prefix = root_pkg_label_override_ + '/';
  }
  std::error_code error;
  const auto path = WeaklyCanonicalPath(fs::path(unit.source->path), error);
  fs::path relative;
  if (!error) {
    relative = path.lexically_relative(WeaklyCanonicalPath(base, error));
  }
  if (error || relative.empty() || *relative.begin() == "..") {
    relative = fs::path(unit.source->path).filename();
  }
  return prefix + relative.generic_string();
}

void ModuleLoader::MergeDiagnostics(size_t entry_start) {
  std::vector<std::pair<const Source*, size_t>> loaded;
  loaded.reserve(program_.units.size());
  for (const auto& unit : program_.units) {
    loaded.emplace_back(unit->source, 0);
  }
  merge_diagnostics(entry_, entry_start, loaded);
}

void ModuleLoader::CaptureStdOverlays() {
  if (StdRoot().empty()) {
    return;
  }
  for (const auto module : sealed_method_modules) {
    if (std::ranges::any_of(program_.units, [&](const auto& unit) {
          return unit->module.name == module;
        })) {
      continue;
    }
    std::string relative(module);
    std::replace(relative.begin(), relative.end(), '.', '/');
    if (const auto* text = Overlay(StdRoot() / (relative + ".agni"))) {
      program_.std_overlays.emplace(module, *text);
    }
  }
}

Program ModuleLoader::Run() {
  const size_t entry_start = entry_.diagnostics.size();
  // Total unknown until the walk ends; the entry unit is loaded already.
  const LoadProgress stage(observer_, program_.units.size());
  try {
    Prefetch();
    VisitImports(0);
    for (auto& unit : program_.units) {
      unit->runtime_path = RuntimePath(*unit);
    }
    CaptureStdOverlays();
  } catch (const Stop&) {
    CaptureStdOverlays();
    MergeDiagnostics(entry_start);
    if (partial_) {
      return std::move(program_);
    }
    throw;
  }
  MergeDiagnostics(entry_start);
  if (!partial_ && entry_.diagnostics.size() > entry_start) {
    throw Stop{};
  }
  snapshots_.Finish(program_, discovered_export_routes_);
  return std::move(program_);
}

}  // namespace crux::modules_internal

namespace crux {
namespace fs = std::filesystem;
Program DiscoverModules(Source& entry, Module module, const fs::path& root,
                        const SourcePlan* plan, const BuildConfig& build,
                        const ModuleReuse& reuse, LoadObserver& observer,
                        SnapshotProvider& snapshots,
                        const DiscoveryInputs& inputs) {
  modules_internal::ModuleLoader loader(entry, std::move(module), root, plan,
                                        build, reuse, observer, snapshots,
                                        inputs);
  return loader.Run();
}

}  // namespace crux
