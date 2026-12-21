#include "driver/ArtifactPublication.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <expected>
#include <filesystem>
#include <iostream>
#include <optional>
#include <string>
#include <system_error>
#include <unordered_set>
#include <vector>

#include "base/concurrency/WorkerLimits.hpp"
#include "base/concurrency/WorkerPool.hpp"
#include "base/Digest.hpp"
#include "cache/Manifest.hpp"
#include "cache/StdlibCache.hpp"
#include "cache/StdlibEligibility.hpp"
#include "daemon.hpp"
#include "driver/CacheState.hpp"
#include "driver/CguArtifacts.hpp"
#include "driver/SnapshotPlan.hpp"
#include "model/Function.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"
#include "partition/CrossUnit.hpp"
#include "partition/Partition.hpp"
#include "platform/Environment.hpp"
#include "platform/Files.hpp"
#include "platform/InputLimits.hpp"
#include "support/ToolName.hpp"

namespace Agni {
namespace fs = std::filesystem;
void PublishBuiltObjects(const Program& program, const Partition& cgus,
                         const SnapshotPlan& snapshots,
                         const CacheState& cache_state, CguArtifacts& artifacts,
                         size_t jobs) {
  const bool copying = cgus.m_CrossUnitInline;
  // Built objects go to the store (D40) before the link; one that cannot be
  // stored
  // is linked from staging.
  if (cache_state.use_store) {
    for (const size_t cgu : artifacts.misses) {
      artifacts.objects[cgu] =
          cache_state.store.Put(artifacts.keys[cgu], artifacts.objects[cgu],
                                artifacts.digests[cgu], artifacts.sizes[cgu]);
    }
    // Phase 3A: best-effort atomic publish of freshly built `shipped_std` CGUs
    // into the global shared stdlib cache (never user/project units).
    if (snapshots.std_cache && snapshots.std_cache->Enabled()) {
      std::unordered_set<const Function*> std_instance_fns;
      if (copying) {
        for (const auto& c : cgus.m_Cgus) {
          if (c.m_StdInstances) {
            for (const auto& cf : c.m_Fns) {
              std_instance_fns.insert(cf.m_Function);
            }
          }
        }
      }
      auto callees_pure_std = [&](size_t cgu_idx) {
        if (!copying || !artifacts.callees[cgu_idx]) {
          return true;
        }
        for (const auto& entry : *artifacts.callees[cgu_idx]) {
          const auto name = DecodeCrossUnitCallee(entry).m_Name;
          const auto fit = cgus.m_Functions.find(name);
          if (fit == cgus.m_Functions.end()) {
            return false;
          }
          if (fit->second->m_Instance &&
              !std_instance_fns.contains(fit->second)) {
            return false;
          }
          const auto uit = cgus.m_FunctionUnits.find(fit->second);
          if (uit == cgus.m_FunctionUnits.end() || uit->second == 0 ||
              uit->second >= program.m_Units.size() ||
              !program.m_Units[uit->second]->m_ShippedStd) {
            return false;
          }
        }
        return true;
      };
      std::vector<size_t> std_built;
      for (const size_t cgu : artifacts.misses) {
        if (IsStdCacheEligible(program, cgus, cgu) && callees_pure_std(cgu)) {
          std_built.push_back(cgu);
        }
      }
      if (!std_built.empty()) {
        const size_t pub_workers = jobs ? std::min(jobs, std_built.size())
                                        : DefaultWorkers(std_built.size());
        (void)RunPool(pub_workers, std_built.size(), [&](size_t idx) {
          const size_t cgu = std_built[idx];
          snapshots.std_cache->PublishObject(artifacts.keys[cgu],
                                             artifacts.objects[cgu],
                                             artifacts.sizes[cgu]);
          if (copying && artifacts.callees[cgu]) {
            snapshots.std_cache->PublishCallees(artifacts.base_keys[cgu],
                                                *artifacts.callees[cgu]);
          }
          return true;
        });
      }
    }
  }
}
std::expected<void, std::string> PublishObjectManifest(
    const Partition& cgus, const CacheState& cache_state,
    const CguArtifacts& artifacts, const Digest& executable) {
  const size_t cgu_count = cgus.m_Cgus.size();
  // Written last (D40): it vouches only for objects already in the store and
  // the
  // executable already published; an interrupted build leaves the old manifest,
  // whose records then fail verification and only cause rebuilds. Test hook
  // (P1c 14c): die here like a killed build, no cleanup (staging stays).
  const auto cache_fault = TryEnvironmentValue("AGNI_INTERNAL_CACHE_FAULT");
  if (!daemon_is_server_process() && cache_fault &&
      *cache_fault == "before-manifest") {
    std::fflush(nullptr);
    std::_Exit(75);
  }
  if (cgus.m_CrossUnitInline) {
    // P2 a4: before the manifest whose copy_key entries it steers to (a build
    // cut off between the two only misses: a record never vouches for an
    // object).
    std::vector<CopyRecord> current;
    current.reserve(cgu_count);
    for (size_t i = 0; i < cgu_count; ++i) {
      if (artifacts.callees[i]) {
        current.push_back({artifacts.base_keys[i], *artifacts.callees[i]});
      }
    }
    const auto next = NextCopies(
        current,
        cache_state.copy_records ? &*cache_state.copy_records : nullptr,
        cgu_count);
    if (next) {
      if (auto wr = TryReplaceFileContents(
              cache_state.copies_file,
              FormatCopies(cache_state.secret, *next));
          !wr) {
        return std::unexpected(wr.error());
      }
    } else {
      std::error_code ignored;
      fs::remove(cache_state.copies_file, ignored);
      std::cerr << k_ToolName << ": note: the build cache copy records of "
                << cgu_count << " code generation units exceed "
                << CopiesSizeBound(cgu_count)
                << " bytes; their objects are not reused\n";
    }
  }
  std::vector<ManifestEntry> current;
  current.reserve(cgu_count);
  for (size_t i = 0; i < cgu_count; ++i) {
    current.push_back(
        {artifacts.keys[i], artifacts.digests[i], artifacts.sizes[i]});
  }
  // The test-only AGNI_INTERNAL_MANIFEST_ENTRY_LIMIT lowers the bound, so the
  // not-written branch below runs on a small program.
  static const size_t kEntryLimit = ReadLoweredLimit(
      "AGNI_INTERNAL_MANIFEST_ENTRY_LIMIT", k_ManifestEntryLimit);
  const auto text =
      cgu_count > kEntryLimit
          ? std::nullopt
          : FormatManifest(
                cache_state.secret,
                NextManifest(
                    current, executable,
                    cache_state.manifest ? &*cache_state.manifest : nullptr));
  if (text) {
    if (auto wr = TryReplaceFileContents(cache_state.manifest_file, *text);
        !wr) {
      return std::unexpected(wr.error());
    }
  } else {
    // Over manifest_entry_limit CGUs no manifest can be read back: the stale
    // one is removed (it can only cause misses) and every build of this program
    // rebuilds.
    std::error_code ignored;
    fs::remove(cache_state.manifest_file, ignored);
    std::fprintf(
        stderr,
        "%s: note: %zu code generation units exceed the build cache "
        "manifest limit (%zu); no objects are reused for this program\n",
        std::string(k_ToolName).c_str(), cgu_count, kEntryLimit);
  }
  return {};
}
}  // namespace Agni
