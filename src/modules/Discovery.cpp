#include "modules/Discovery.hpp"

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

#include "base/Cancellation.hpp"
#include "diagnostics/Recovery.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"
#include "modules/LoadObserver.hpp"
#include "modules/InputLog.hpp"
#include "modules/Loader.hpp"
#include "modules/SnapshotProvider.hpp"
#include "modules/SourceProvider.hpp"
#include "source/BodySkips.hpp"
#include "source/FilesystemProbe.hpp"
#include "source/InputProbe.hpp"
#include "source/PackagePlan.hpp"
#include "source/ShippedStd.hpp"
#include "source/SourceFile.hpp"
#include "syntax/Parser.hpp"
#include "syntax/Selection.hpp"
#include "target.hpp"

namespace Agni::modules_internal {

ModuleLoader::~ModuleLoader() {
  for (const auto& [path, parsed] : prefetched_) {
    ReleaseSource(*parsed.source);
  }
}

ModuleLoader::ModuleLoader(Source& entry, const fs::path& root,
                           const SourcePlan* plan, const BuildConfig& build,
                           const ModuleReuse& callbacks, LoadObserver& reports,
                           SnapshotProvider& session,
                           const DiscoveryInputs& inputs)
    : entry_(entry),
      root_raw_(root),
      source_plan_(plan),
      reuse_(callbacks),
      observer_(reports),
      sources_(inputs.sources),
      body_skips_(inputs.skips),
      snapshots_(session),
      decl_only_std_(inputs.decl_only_std),
      partial_(inputs.keep_partial) {
  program_.build = build;
  program_.target = build.target;
}

bool ModuleLoader::Init(Module module, std::string_view label_override) {
  std::error_code root_ec;
  root_ = fs::canonical(root_raw_, root_ec);
  if (root_ec) {
    FailAndStop(entry_, "E0002",
                "cannot access module root '" + root_raw_.string() +
                    "': " + root_ec.message(),
                {0, 0});
    return false;
  }
  RecordProbe(program_.inputs_log, InputProbe::Kind::Canonical, root_raw_,
              ProbePathBytes(root_));
  auto unit = std::make_unique<Unit>();
  unit->source = &entry_;
  unit->module = std::move(module);
  std::optional<BuildConfig> package_build;
  if (!TrySelectTarget(
          entry_, unit->module,
          program_.build.for_package(
              source_plan_ ? source_plan_->m_EntryPackage : std::string_view{},
              package_build),
          unit->inactive_spans)) {
    return false;
  }
  unit->shipped_std = ShippedStdEntry(unit->module.name);
  if (!TryRefuseStdOnly(*unit)) {
    return false;
  }
  if (source_plan_) {
    const auto& package =
        source_plan_->m_Packages.at(source_plan_->m_EntryPackage);
    if (package.m_Entry.empty() || !EntryFile(package.m_Entry) ||
        !EquivalentFiles(package.m_Entry, fs::path(entry_.m_Path))) {
      FailAndStop(
          entry_, "E0005",
          "source input does not match the explicitly resolved entry package",
          {0, 0});
      return false;
    }
    unit->package_id = source_plan_->m_EntryPackage;
    unit->module.name = unit->package_id + '.' + unit->module.name;
    names_[unit->package_id + "#entry"] = 0;
  }
  names_[unit->module.name] = 0;
  program_.units.push_back(std::move(unit));

  // Preserve admission before session initialization. No snapshot or worker
  // should see an entry that failed target selection or root validation.
  snapshots_.Start();
  root_pkg_label_override_ = std::string(label_override);
  return true;
}

std::string ModuleLoader::RuntimePath(const Unit& unit) {
  fs::path base = root_;
  std::string prefix;
  if (source_plan_) {
    base = source_plan_->m_Packages.at(unit.package_id).m_SourceRoot;
    if (unit.package_id != source_plan_->m_EntryPackage) {
      prefix = source_plan_->m_Packages.at(unit.package_id).m_Label + '/';
    } else if (!root_pkg_label_override_.empty()) {
      prefix = root_pkg_label_override_ + '/';
    }
  } else if (!root_pkg_label_override_.empty()) {
    prefix = root_pkg_label_override_ + '/';
  }
  std::error_code error;
  const auto path = WeaklyCanonicalPath(fs::path(unit.source->m_Path), error);
  fs::path relative;
  if (!error) {
    relative = path.lexically_relative(WeaklyCanonicalPath(base, error));
  }
  if (error || relative.empty() || *relative.begin() == "..") {
    relative = fs::path(unit.source->m_Path).filename();
  }
  return prefix + relative.generic_string();
}

void ModuleLoader::MergeDiagnostics(size_t entry_start) {
  std::vector<std::pair<const Source*, size_t>> loaded;
  loaded.reserve(program_.units.size());
  for (const auto& unit : program_.units) {
    loaded.emplace_back(unit->source, 0);
  }
  ::Agni::MergeDiagnostics(entry_, entry_start, loaded);
}

void ModuleLoader::CaptureStdOverlays() {
  if (StdRoot().empty()) {
    return;
  }
  for (const auto module : k_SealedMethodModules) {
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

LoadOutcome ModuleLoader::TryRun(Program& out) {
  const size_t entry_start = entry_.m_Diagnostics.size();
  // Total unknown until the walk ends; the entry unit is loaded already.
  const LoadProgress stage(observer_, program_.units.size());
  LoadOutcome outcome = Prefetch();
  if (outcome == LoadOutcome::kOk) {
    outcome = VisitImports(0);
  }
  if (outcome == LoadOutcome::kCancelled) {
    return LoadOutcome::kCancelled;
  }
  if (outcome == LoadOutcome::kStopped) {
    CaptureStdOverlays();
    MergeDiagnostics(entry_start);
    if (partial_) {
      out = std::move(program_);
      return LoadOutcome::kOk;
    }
    return LoadOutcome::kStopped;
  }
  for (auto& unit : program_.units) {
    unit->runtime_path = RuntimePath(*unit);
  }
  CaptureStdOverlays();
  MergeDiagnostics(entry_start);
  if (!partial_ && entry_.m_Diagnostics.size() > entry_start) {
    return LoadOutcome::kStopped;
  }
  snapshots_.Finish(program_, discovered_export_routes_);
  out = std::move(program_);
  return LoadOutcome::kOk;
}

}  // namespace Agni::modules_internal

namespace Agni {
namespace fs = std::filesystem;
LoadOutcome TryDiscoverModules(Source& entry, Module module,
                               const fs::path& root, const SourcePlan* plan,
                               const BuildConfig& build,
                               const ModuleReuse& reuse, LoadObserver& observer,
                               SnapshotProvider& snapshots,
                               const DiscoveryInputs& inputs, Program& out) {
  modules_internal::ModuleLoader loader(entry, root, plan, build, reuse,
                                        observer, snapshots, inputs);
  if (!loader.Init(std::move(module), inputs.label_override)) {
    return LoadOutcome::kStopped;
  }
  return loader.TryRun(out);
}
Program DiscoverModules(Source& entry, Module module, const fs::path& root,
                        const SourcePlan* plan, const BuildConfig& build,
                        const ModuleReuse& reuse, LoadObserver& observer,
                        SnapshotProvider& snapshots,
                        const DiscoveryInputs& inputs) {
  Program out;
  const LoadOutcome outcome =
      TryDiscoverModules(entry, std::move(module), root, plan, build, reuse,
                         observer, snapshots, inputs, out);
  if (outcome == LoadOutcome::kCancelled) {
    SetThreadBail(ThreadBailKind::Cancelled);
  } else if (outcome == LoadOutcome::kStopped) {
    SetThreadBail(ThreadBailKind::Stop);
  }
  return out;
}

}  // namespace Agni
