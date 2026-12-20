#ifndef AGNI_SRC_MODULES_SNAPSHOT_PROVIDER_H_
#define AGNI_SRC_MODULES_SNAPSHOT_PROVIDER_H_

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "base/FileMetadata.hpp"
#include "model/module.h"
#include "model/program.h"
#include "modules/candidate.h"
#include "source/ExportRoute.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"

namespace Agni {

// Only the producing session interprets these references. A prefetch worker
// can discard its own result, but only the serial walk can attach it.
struct DeferredModuleLinks;
// Move-only from worker to walk. Destruction stays with the originating
// provider, including when an unused candidate is dropped.
struct DeleteModuleLinks {
  void (*release)(DeferredModuleLinks*) noexcept = nullptr;
  void operator()(DeferredModuleLinks* links) const noexcept { release(links); }
};
using ModuleLinks = std::unique_ptr<DeferredModuleLinks, DeleteModuleLinks>;

struct SnapshotDestination {
  std::unique_ptr<Source>& source;
  Module& module;
  std::vector<Span>& inactive;
  ModuleLinks& links;
  FileStatMeta& stat;
  bool& stale;
};

using DiscoveredRoutes =
    std::map<std::pair<std::string, std::string>, ModuleExportRoute>;

struct SnapshotProvider {
  // Start after validating the root unit and before scheduling workers.
  virtual void Start() = 0;
  virtual bool CanRead(bool is_std, const std::string& package) const = 0;
  virtual bool NamesPackage(const std::string& package) const = 0;
  // The first prefetch probe reconstructs the canonical path from the index.
  // Later probes already have a canonical path and leave direct_path null.
  virtual bool Read(bool is_std, const std::string& package,
                    const std::filesystem::path& path,
                    SnapshotDestination destination,
                    std::filesystem::path* direct_path = nullptr) const = 0;
  virtual void EnqueueDependencies(
      const std::filesystem::path& seed, const std::string& package,
      bool is_std, std::set<std::filesystem::path>& seen,
      std::vector<ModuleCandidate>& wave) const = 0;
  virtual const ModuleExportRoute* FindRoute(std::string_view module,
                                             std::string_view symbol) const = 0;
  virtual int64_t NowNs() const = 0;
  virtual bool HopFresh(const ModuleExportHop& hop,
                        const std::filesystem::path& path,
                        int64_t now_ns) const = 0;

  // Walk order determines fixup indices, including rollback after an error.
  virtual void MarkStale() = 0;
  virtual void Attach(size_t index, ModuleLinks links) = 0;
  virtual void Trim(size_t size) = 0;
  virtual void Finish(Program& program, DiscoveredRoutes& routes) = 0;

  const bool has_std;
  const bool enabled;

 protected:
  SnapshotProvider(bool std_enabled, bool package_enabled)
      : has_std(std_enabled), enabled(std_enabled || package_enabled) {}
  ~SnapshotProvider() = default;
};

}  // namespace Agni

#endif  // AGNI_SRC_MODULES_SNAPSHOT_PROVIDER_H_
