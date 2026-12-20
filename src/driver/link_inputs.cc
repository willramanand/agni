#include "driver/link_inputs.h"

#include <cstddef>
#include <filesystem>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "cache/stdlib_cache.h"
#include "cache/stdlib_eligibility.h"
#include "codegen/cgu.hpp"
#include "driver/cache_state.h"
#include "driver/cgu_artifacts.h"
#include "driver/file_plan.h"
#include "driver/file_request.h"
#include "driver/link_runtime.h"
#include "driver/link_staging.h"
#include "driver/shared_dependencies.h"
#include "link/std_bundle.h"
#include "noop.hpp"
#include "stage_timer.hpp"
#include "target.hpp"

namespace crux {
namespace fs = std::filesystem;
std::vector<std::string> OrderLinkInputs(const SharedDependencyPlan& plan,
                                         const SharedDependencies& shared,
                                         bool coff_indexed_bundle,
                                         bool use_persistent_link_cache) {
  const size_t cgu_count = plan.cgus.cgus.size();
  std::vector<std::string> link_inputs;
  link_inputs.reserve(cgu_count + 4);
  // Phase 4B: at O0 executable links with >= 4 `shipped_std` CGUs (not already
  // in `dev-deps`), collapse those stdlib objects into a single verified
  // deterministic static archive (cached under `<cache_root>/bundles/` in
  // incremental mode, staged under `--no-incremental` so `--verify-incremental`
  // stays byte-identical).
  std::optional<fs::path> std_bundle_path;
  std::vector<bool> bundled_cgu(cgu_count, false);
  if (!plan.file_plan.optimize && plan.file_request.library_kind.empty() &&
      plan.file_request.sanitize.empty()) {
    std::vector<StdBundleMember> std_members;
    for (size_t i = 0; i < cgu_count; ++i) {
      if (is_std_cache_eligible(plan.program, plan.cgus, i) &&
          !shared.units[i]) {
        std_members.push_back(StdBundleMember{plan.artifacts.keys[i],
                                              plan.artifacts.digests[i],
                                              plan.artifacts.objects[i]});
      }
    }
    if (std_members.size() >= kStdBundleMinObjects) {
      StageScope bundle_stage("std_bundle");
      std_bundle_path = PrepareStdBundle(
          plan.cache_state.secret, plan.file_plan.triple,
          plan.file_plan.selected->arch, std::move(std_members),
          use_persistent_link_cache ? plan.file_request.cache_root : fs::path{},
          plan.staging.path /
              (coff_indexed_bundle ? "std-bundle.lib" : "std-bundle.a"),
          use_persistent_link_cache ? &plan.cache_state.stat_index : nullptr,
          coff_indexed_bundle);
      if (std_bundle_path) {
        for (size_t i = 0; i < cgu_count; ++i) {
          if (is_std_cache_eligible(plan.program, plan.cgus, i) &&
              !shared.units[i]) {
            bundled_cgu[i] = true;
          }
        }
      }
    }
  }
  bool bundle_inserted = false;
  for (size_t i = 0; i < cgu_count; ++i) {
    if (shared.units[i]) {
      continue;
    }
    if (bundled_cgu[i]) {
      if (!bundle_inserted) {
        if (coff_indexed_bundle) {
          link_inputs.push_back(std_bundle_path->string());
        } else {
          link_inputs.emplace_back("--whole-archive");
          link_inputs.push_back(std_bundle_path->string());
          link_inputs.emplace_back("--no-whole-archive");
        }
        bundle_inserted = true;
      }
      continue;
    }
    link_inputs.push_back(plan.artifacts.objects[i].string());
  }
  if (!shared.result || !shared.result->includes_runtime) {
    link_inputs.push_back(plan.runtime.linked_runtime.string());
  }
  for (size_t v = 0; v < plan.runtime.vendored.archives.size(); ++v) {
    if (!shared.archives[v]) {
      link_inputs.push_back(plan.runtime.vendored.archives[v].string());
    }
  }
  // VG G3a (PK.2): compiled host C / C++ archives from [c-source.*].
  for (const auto& archive : plan.file_request.link_archives) {
    link_inputs.push_back(archive);
  }
  if (shared.result) {
    link_inputs.push_back(shared.result->link_input.string());
  }
  link_inputs.push_back(plan.runtime.linked_int128.string());
  for (const size_t size : plan.artifacts.sizes) {
    plan.timings.counters.link_input_bytes += size;
  }
  plan.timings.counters.link_input_bytes +=
      plan.file_plan.runtime_bytes.size() + plan.file_plan.int128_bytes.size();

  return link_inputs;
}
}  // namespace crux
