#ifndef AGNI_SRC_DRIVER_SHARED_DEPENDENCIES_H_
#define AGNI_SRC_DRIVER_SHARED_DEPENDENCIES_H_
#include <cstddef>
#include <optional>
#include <vector>

#include "link/DevDeps.hpp"

namespace Agni {
struct BuildIdentity;
struct CacheState;
struct CguArtifacts;
struct FilePlan;
struct FileRequest;
struct LinkRuntime;
struct Partition;
struct Program;
struct ScratchDirectory;
struct Timings;

// Only omit objects and archives from the executable if a usable shared
// library contains them. Each mask follows its original link order.
struct SharedDependencies {
  std::optional<DevDepsResult> result;
  std::vector<bool> units;
  std::vector<bool> archives;
};

struct SharedDependencyPlan {
  const FileRequest& file_request;
  const FilePlan& file_plan;
  const BuildIdentity& build_identity;
  const Program& program;
  const Partition& cgus;
  const CguArtifacts& artifacts;
  const LinkRuntime& runtime;
  const ScratchDirectory& staging;
  CacheState& cache_state;
  Timings& timings;
  size_t link_threads;

  SharedDependencies Prepare(bool windows_os,
                             bool use_persistent_link_cache) const;

 private:
  DevDepsKeyInput Key(bool include_runtime) const;
  void PrepareWindows(SharedDependencies& shared) const;
  void PrepareElf(SharedDependencies& shared) const;
};
}  // namespace Agni
#endif  // AGNI_SRC_DRIVER_SHARED_DEPENDENCIES_H_
