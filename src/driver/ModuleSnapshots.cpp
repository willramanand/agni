#include "driver/ModuleSnapshots.hpp"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "base/FileMetadata.hpp"
#include "cache/snapshot/PackageStore.hpp"
#include "cache/snapshot/References.hpp"
#include "cache/snapshot/SnapshotStore.hpp"
#include "model/Program.hpp"
#include "modules/Candidate.hpp"
#include "modules/PathScope.hpp"
#include "modules/SnapshotProvider.hpp"
#include "source/ExportRoute.hpp"
#include "source/ShippedStd.hpp"
#include "source/SourceFile.hpp"

namespace Agni {

namespace fs = std::filesystem;

struct DeferredModuleLinks {
  StdSnapshotUnitFixups fixups;
};

SessionSnapshots::SessionSnapshots(
    const StdSnapshot* standard,
    const std::unordered_map<std::string, const PackageSnapshot*>* packages,
    const std::unordered_map<std::string, fs::path>* roots)
    : SnapshotProvider(standard != nullptr, packages && !packages->empty()),
      standard_(standard),
      packages_(packages),
      roots_(roots) {}

void SessionSnapshots::Start() {
  if (k_Enabled) {
    read_time_ns_ = StdSnapshotNowNs();
    hydration_ = std::make_shared<StdSnapshotHydration>();
  }
}
bool SessionSnapshots::Resolve(bool is_std, const std::string& package_id,
                               const StdSnapshot*& out_bundle,
                               fs::path& out_root) const {
  if (is_std) {
    if (!standard_ || ShippedStdRoot().empty()) {
      return false;
    }
    out_bundle = standard_;
    out_root = ShippedStdRoot();
    return true;
  }
  if (!packages_ || !roots_ || package_id.empty()) {
    return false;
  }
  const auto sit = packages_->find(package_id);
  const auto rit = roots_->find(package_id);
  if (sit == packages_->end() || !sit->second || rit == roots_->end() ||
      rit->second.empty()) {
    return false;
  }
  out_bundle = &sit->second->m_Bundle;
  out_root = rit->second;
  return true;
}

bool SessionSnapshots::CanRead(bool is_std, const std::string& package) const {
  const StdSnapshot* bundle = nullptr;
  fs::path root;
  return Resolve(is_std, package, bundle, root);
}
bool SessionSnapshots::NamesPackage(const std::string& package) const {
  return packages_ && packages_->contains(package);
}
bool SessionSnapshots::Read(bool is_std, const std::string& package,
                            const fs::path& path,
                            SnapshotDestination destination,
                            fs::path* direct_path) const {
  const StdSnapshot* bundle = nullptr;
  fs::path root;
  if (!Resolve(is_std, package, bundle, root) || !WithinRoot(path, root))
    return false;
  const auto rel = path.lexically_relative(root);
  if (rel.empty() || *rel.begin() == "..") return false;
  const auto index = bundle->FindRelPath(rel.generic_string());
  if (!index) return false;
  const auto& unit = bundle->m_Units[*index];
  if (direct_path)
    *direct_path = (root / fs::path(unit.m_RelPath)).make_preferred();
  const auto& canonical = direct_path ? *direct_path : path;
  if (!VerifyStdSnapshotUnitFresh(unit, canonical, read_time_ns_,
                                  destination.m_Stat)) {
    destination.m_Stale = true;
    return false;
  }
  auto source = std::make_unique<Source>();
  ModuleLinks links(
      new DeferredModuleLinks{},
      DeleteModuleLinks{
          [](DeferredModuleLinks* payload) noexcept { delete payload; }});
  if (!bundle->DecodeUnit(*index, canonical, *source, destination.m_Module,
                          destination.m_Inactive, links->fixups)) {
    destination.m_Stale = true;
    return false;
  }
  destination.m_Source = std::move(source);
  destination.m_Links = std::move(links);
  return true;
}

void SessionSnapshots::EnqueueDependencies(
    const fs::path& seed_path, const std::string& package, bool is_std_seed,
    std::set<fs::path>& seen, std::vector<ModuleCandidate>& wave) const {
  const StdSnapshot* bundle = nullptr;
  fs::path snap_root;
  if (!Resolve(is_std_seed, package, bundle, snap_root) ||
      !WithinRoot(seed_path, snap_root)) {
    return;
  }
  const fs::path rel = seed_path.lexically_relative(snap_root);
  if (rel.empty() || *rel.begin() == "..") {
    return;
  }
  const auto seed_idx = bundle->FindRelPath(rel.generic_string());
  if (!seed_idx) {
    return;
  }
  std::vector<size_t> stack{*seed_idx};
  while (!stack.empty()) {
    const size_t cur = stack.back();
    stack.pop_back();
    for (const auto& dep_mod : bundle->m_Units[cur].m_DepModules) {
      const auto dep_idx = bundle->FindModule(dep_mod);
      if (!dep_idx) {
        continue;
      }
      const fs::path dep_path = snap_root / bundle->m_Units[*dep_idx].m_RelPath;
      if (seen.insert(dep_path).second) {
        wave.push_back({dep_path, package, is_std_seed});
        stack.push_back(*dep_idx);
      }
    }
  }
}

const ModuleExportRoute* SessionSnapshots::FindRoute(
    std::string_view module, std::string_view symbol) const {
  return standard_ ? standard_->FindExportRoute(module, symbol) : nullptr;
}
int64_t SessionSnapshots::NowNs() const { return StdSnapshotNowNs(); }
bool SessionSnapshots::HopFresh(const ModuleExportHop& hop,
                                const fs::path& path, int64_t now_ns) const {
  FileStatMeta out_stat{};
  return VerifyStdSnapshotFileFresh(hop.m_SourceBlake3, hop.m_Stat,
                                    hop.m_SourceSize, hop.m_StoredAtNs, path,
                                    now_ns, out_stat);
}

void SessionSnapshots::MarkStale() {
  if (hydration_) hydration_->m_AnyStaleOnDisk = true;
}
void SessionSnapshots::Attach(size_t index, ModuleLinks links) {
  if (hydration_->m_UnitFixups.size() <= index)
    hydration_->m_UnitFixups.resize(index + 1);
  hydration_->m_UnitFixups[index] = std::move(links->fixups);
}
void SessionSnapshots::Trim(size_t size) {
  if (hydration_ && hydration_->m_UnitFixups.size() > size)
    hydration_->m_UnitFixups.resize(size);
}
void SessionSnapshots::Finish(Program& program,
                              DiscoveredRoutes& discovered_export_routes) {
  if (!discovered_export_routes.empty()) {
    if (!hydration_) {
      hydration_ = std::make_shared<StdSnapshotHydration>();
    }
    for (auto& [_, route] : discovered_export_routes) {
      hydration_->m_ExportRoutes.push_back(std::move(route));
    }
  }
  if (hydration_) {
    hydration_->m_UnitFixups.resize(program.m_Units.size());
    program.m_SnapshotHydration = std::move(hydration_);
  }
}

}  // namespace Agni
