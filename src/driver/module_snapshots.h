#ifndef AGNI_SRC_DRIVER_MODULE_SNAPSHOTS_H_
#define AGNI_SRC_DRIVER_MODULE_SNAPSHOTS_H_

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "model/program.h"
#include "modules/candidate.h"
#include "modules/snapshot_provider.h"
#include "source/export_route.h"

namespace crux {

struct StdSnapshot;
struct StdSnapshotHydration;
struct PackageSnapshot;

class SessionSnapshots final : public SnapshotProvider {
 public:
  SessionSnapshots(
      const StdSnapshot* standard,
      const std::unordered_map<std::string, const PackageSnapshot*>* packages,
      const std::unordered_map<std::string, std::filesystem::path>* roots);
  void Start() override;
  bool CanRead(bool is_std, const std::string& package) const override;
  bool NamesPackage(const std::string& package) const override;
  bool Read(bool is_std, const std::string& package,
            const std::filesystem::path& path, SnapshotDestination destination,
            std::filesystem::path* direct_path) const override;
  void EnqueueDependencies(const std::filesystem::path& seed,
                           const std::string& package, bool is_std,
                           std::set<std::filesystem::path>& seen,
                           std::vector<ModuleCandidate>& wave) const override;
  const ModuleExportRoute* FindRoute(std::string_view module,
                                     std::string_view symbol) const override;
  int64_t NowNs() const override;
  bool HopFresh(const ModuleExportHop& hop, const std::filesystem::path& path,
                int64_t now_ns) const override;
  void MarkStale() override;
  void Attach(size_t index,
              std::shared_ptr<DeferredModuleLinks> links) override;
  void Trim(size_t size) override;
  void Finish(Program& program, DiscoveredRoutes& routes) override;

 private:
  bool Resolve(bool is_std, const std::string& package,
               const StdSnapshot*& out_bundle,
               std::filesystem::path& out_root) const;
  const StdSnapshot* standard_;
  const std::unordered_map<std::string, const PackageSnapshot*>* packages_;
  const std::unordered_map<std::string, std::filesystem::path>* roots_;
  int64_t read_time_ns_ = 0;
  std::shared_ptr<StdSnapshotHydration> hydration_;
};

}  // namespace crux

#endif  // AGNI_SRC_DRIVER_MODULE_SNAPSHOTS_H_
