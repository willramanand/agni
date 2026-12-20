#ifndef AGNI_SRC_MODULES_DISCOVERY_H_
#define AGNI_SRC_MODULES_DISCOVERY_H_

#include <cstddef>
#include <filesystem>
#include <string_view>
#include <vector>

#include "base/FileMetadata.hpp"
#include "model/module.h"
#include "model/program.h"
#include "source/ModuleLookup.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"
#include "target.hpp"

namespace Agni {

struct SnapshotProvider;
struct BodySkips;

struct LoadObserver;
struct SourcePlan;
struct SourceProvider;

// All callbacks can run on worker threads. A hit returns validated source,
// while a miss can still return bytes requiring source validation.
struct ModuleReuse {
  bool (*lookup)(const std::filesystem::path&, size_t, ModuleAstLookup&);
  bool (*decode)(const BodySkips*, const std::filesystem::path&,
                 const ModuleAstLookup&, const Source&, Module&);
  void (*store)(const std::filesystem::path&, const FileStatMeta&,
                const Source&, const std::vector<Span>&, const Module&);
};

// Borrowed through the synchronous walk, including its prefetch workers.
struct DiscoveryInputs {
  const SourceProvider* sources = nullptr;
  const BodySkips* skips = nullptr;
  bool keep_partial = false;
  bool decl_only_std = false;
  std::string_view label_override = {};
};

enum class LoadOutcome {
  kOk,
  kStopped,
  kCancelled,
};

[[nodiscard]] LoadOutcome TryDiscoverModules(
    Source& entry, Module module, const std::filesystem::path& root,
    const SourcePlan* plan, const BuildConfig& build, const ModuleReuse& reuse,
    LoadObserver& observer, SnapshotProvider& snapshots,
    const DiscoveryInputs& inputs, Program& out);

Program DiscoverModules(Source& entry, Module module,
                        const std::filesystem::path& root,
                        const SourcePlan* plan, const BuildConfig& build,
                        const ModuleReuse& reuse, LoadObserver& observer,
                        SnapshotProvider& snapshots,
                        const DiscoveryInputs& inputs);

}  // namespace Agni

#endif  // AGNI_SRC_MODULES_DISCOVERY_H_
