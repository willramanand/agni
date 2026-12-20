#include "driver/shared_dependencies.h"

#include <algorithm>
#include <cstddef>
#include <string>
#include <utility>
#include <vector>

#include "cache/manifest.h"
#include "cache/stdlib_cache.h"
#include "cache/stdlib_eligibility.h"
#include "codegen/cgu.hpp"
#include "driver/build_identity.h"
#include "driver/cache_state.h"
#include "driver/cgu_artifacts.h"
#include "driver/coff_cache.h"
#include "driver/file_plan.h"
#include "driver/file_request.h"
#include "driver/link_runtime.h"
#include "driver/link_staging.h"
#include "hash.hpp"
#include "link/coff_inspection.h"
#include "link/dev_deps.h"
#include "link/dev_index.h"
#include "link/dev_partition.h"
#include "link/std_bundle.h"
#include "noop.hpp"
#include "stage_timer.hpp"
#include "target.hpp"

namespace crux {
DevDepsKeyInput SharedDependencyPlan::Key(bool include_runtime) const {
  DevDepsKeyInput key;
  key.triple = file_plan.triple;
  key.arch = file_plan.selected->arch;
  key.debug_name = file_plan.debug_name;
  key.linker_identity = build_identity.request.toolchain.linker + "\n" +
                        build_identity.request.toolchain.environment;
  key.runtime_fp = build_identity.runtime_fp;
  key.int128_fp = build_identity.int128_fp;
  key.system_links = runtime.system_links;

  key.include_runtime = include_runtime;
  return key;
}

void SharedDependencyPlan::PrepareWindows(SharedDependencies& shared) const {
  const size_t cgu_count = cgus.cgus.size();
  std::vector<CoffSymbolSummary> exe_summaries;
  bool exe_ok = true;
  for (size_t i = 0; i < cgu_count && exe_ok; ++i) {
    if (is_std_cache_eligible(program, cgus, i)) {
      continue;
    }
    CoffSymbolSummary sum;
    const std::string key_str = "o:" + to_hex(artifacts.digests[i]);
    if (!InspectCachedCoff(key_str, artifacts.objects[i], object_size_limit,
                           false, sum)) {
      exe_ok = false;
    } else {
      exe_summaries.push_back(std::move(sum));
    }
  }
  for (const auto& archive : file_request.link_archives) {
    if (!exe_ok) {
      break;
    }
    CoffSymbolSummary sum;
    const auto raw_dig =
        cache_state.stat_index.raw_fingerprint_of(archive, object_size_limit);
    const std::string key_str = raw_dig ? ("a:" + *raw_dig) : std::string();
    if (!InspectCachedCoff(key_str, archive, object_size_limit, true, sum)) {
      exe_ok = false;
    } else {
      exe_summaries.push_back(std::move(sum));
    }
  }
  if (exe_ok) {
    std::vector<size_t> cand_cgu_idx;
    std::vector<size_t> cand_vendor_idx;
    std::vector<std::string> vendor_digests(runtime.vendored.archives.size());
    auto all_cand_key = Key(true);
    for (size_t i = 0; i < cgu_count; ++i) {
      if (!is_std_cache_eligible(program, cgus, i)) {
        continue;
      }
      cand_cgu_idx.push_back(i);
      all_cand_key.std_members.push_back(StdBundleMember{
          artifacts.keys[i], artifacts.digests[i], artifacts.objects[i]});
    }
    bool all_vendor_digests_ok = true;
    for (size_t v = 0; v < runtime.vendored.archives.size(); ++v) {
      cand_vendor_idx.push_back(v);
      const auto raw_dig = cache_state.stat_index.raw_fingerprint_of(
          runtime.vendored.archives[v], object_size_limit);
      if (raw_dig) {
        vendor_digests[v] = *raw_dig;
        all_cand_key.vendor_members.push_back(DevDepsVendorMember{
            runtime.vendored.archives[v].filename().string(), *raw_dig,
            runtime.vendored.archives[v]});
      } else {
        all_vendor_digests_ok = false;
      }
    }
    if (all_vendor_digests_ok) {
      shared.result = TryDevDepsFastHitWindows(
          cache_state.secret, all_cand_key, exe_summaries,
          file_request.cache_root, &cache_state.stat_index);
    }
    if (shared.result) {
      for (const size_t cgu_i : cand_cgu_idx) {
        shared.units[cgu_i] = true;
      }
      for (const size_t v : cand_vendor_idx) {
        shared.archives[v] = true;
      }
    } else {
      std::vector<DevDepsCandidate> candidates;
      candidates.reserve(cand_cgu_idx.size() + cand_vendor_idx.size() + 1);
      for (const size_t i : cand_cgu_idx) {
        DevDepsCandidate cand;
        cand.kind = DevDepsCandidate::Kind::kStdCgu;
        const std::string key_str = "o:" + to_hex(artifacts.digests[i]);
        cand.eligible =
            InspectCachedCoff(key_str, artifacts.objects[i], object_size_limit,
                              false, cand.symbols);
        candidates.push_back(std::move(cand));
      }
      const size_t vendor_start = candidates.size();
      for (const size_t v : cand_vendor_idx) {
        DevDepsCandidate cand;
        cand.kind = DevDepsCandidate::Kind::kVendorArchive;
        if (!vendor_digests[v].empty()) {
          cand.eligible = InspectCachedCoff(
              "a:" + vendor_digests[v], runtime.vendored.archives[v],
              object_size_limit, true, cand.symbols);
        } else {
          cand.eligible = false;
        }
        candidates.push_back(std::move(cand));
      }
      {
        DevDepsCandidate rt_cand;
        rt_cand.kind = DevDepsCandidate::Kind::kRuntime;
        rt_cand.eligible = InspectCachedCoff(
            "rt:" + build_identity.runtime_fp, runtime.linked_runtime,
            object_size_limit, false, rt_cand.symbols);
        candidates.push_back(std::move(rt_cand));
      }
      const auto mask = PartitionDevDepsWindows(exe_summaries, candidates);
      if (mask.size() == candidates.size()) {
        auto key_in = Key(true);
        std::vector<std::string> export_syms;
        bool all_in_dll = all_vendor_digests_ok;
        for (size_t k = 0; k < candidates.size(); ++k) {
          if (!mask[k]) {
            all_in_dll = false;
            continue;
          }
          if (k < vendor_start) {
            const size_t cgu_i = cand_cgu_idx[k];
            key_in.std_members.push_back(
                StdBundleMember{artifacts.keys[cgu_i], artifacts.digests[cgu_i],
                                artifacts.objects[cgu_i]});
          } else if (k < vendor_start + cand_vendor_idx.size()) {
            const size_t v = cand_vendor_idx[k - vendor_start];
            key_in.vendor_members.push_back(DevDepsVendorMember{
                runtime.vendored.archives[v].filename().string(),
                vendor_digests[v], runtime.vendored.archives[v]});
          }
          for (const auto& sym : candidates[k].symbols.defined_code) {
            if (IsExportableDevDepsSymbol(sym)) {
              export_syms.push_back(sym);
            }
          }
        }
        std::sort(export_syms.begin(), export_syms.end());
        export_syms.erase(std::unique(export_syms.begin(), export_syms.end()),
                          export_syms.end());
        bool spawned_dll_linker = false;
        shared.result = PrepareDevDeps(
            cache_state.secret, key_in, export_syms, runtime.linked_runtime,
            runtime.linked_int128, runtime.system_link_args,
            file_request.cache_root, staging.path, &cache_state.stat_index,
            /*windows_os=*/true, link_threads, &spawned_dll_linker);
        if (spawned_dll_linker) {
          ++timings.counters.processes_spawned;
        }
        if (shared.result) {
          for (size_t k = 0; k < vendor_start; ++k) {
            if (mask[k]) {
              shared.units[cand_cgu_idx[k]] = true;
            }
          }
          for (size_t j = 0; j < cand_vendor_idx.size(); ++j) {
            if (mask[vendor_start + j]) {
              shared.archives[cand_vendor_idx[j]] = true;
            }
          }
          if (all_in_dll) {
            WriteDevDepsFastIndexWindows(cache_state.secret, all_cand_key,
                                         candidates, file_request.cache_root);
          }
        }
      }
    }
  }
}
void SharedDependencyPlan::PrepareElf(SharedDependencies& shared) const {
  // Linux ELF64: vendored C archives use STV_DEFAULT visibility and link
  // cleanly
  // into `libdevdeps-<key32>.so` with `-rpath=$ORIGIN` (both code and data via
  // PIC/GOT/copy-relocs).
  auto key_in = Key(false);
  bool all_digests_ok = true;
  for (const auto& archive : runtime.vendored.archives) {
    const auto raw_dig =
        cache_state.stat_index.raw_fingerprint_of(archive, object_size_limit);
    if (!raw_dig) {
      all_digests_ok = false;
      break;
    }
    key_in.vendor_members.push_back(
        DevDepsVendorMember{archive.filename().string(), *raw_dig, archive});
  }
  if (all_digests_ok) {
    bool spawned_so_linker = false;
    shared.result = PrepareDevDeps(
        cache_state.secret, key_in, {}, {}, runtime.linked_int128,
        runtime.system_link_args, file_request.cache_root, staging.path,
        &cache_state.stat_index, /*windows_os=*/false, link_threads,
        &spawned_so_linker);
    if (spawned_so_linker) {
      ++timings.counters.processes_spawned;
    }
    if (shared.result) {
      std::fill(shared.archives.begin(), shared.archives.end(), true);
    }
  }
}
// Phase 8B: `--dev-shared-deps` (`AGNI_DEV_SHARED_DEPS=1`) pre-linked dynamic
// dev dependencies. On Windows, runs a sound COFF code-vs-data partitioning
// fixpoint so any object/archive exporting a DATA symbol referenced by EXE
// objects stays statically linked; eligible stdlib CGUs + vendored C archives +
// runtime are cached as a single MAC-verified `dev-deps-<key32>.dll` + `.lib`.
// On Linux, caches vendored C archives into `libdevdeps-<key32>.so` with
// `-rpath=$ORIGIN`.

SharedDependencies SharedDependencyPlan::Prepare(
    bool windows_os, bool use_persistent_link_cache) const {
  SharedDependencies shared;
  shared.units.resize(cgus.cgus.size(), false);
  shared.archives.resize(runtime.vendored.archives.size(), false);
  if (file_plan.dev_shared_deps_active && use_persistent_link_cache &&
      !(windows_os && file_request.link_cpp)) {
    StageScope dev_deps_stage("dev_deps");
    if (windows_os) {
      PrepareWindows(shared);
    } else if (!runtime.vendored.archives.empty()) {
      PrepareElf(shared);
    }
  }
  return shared;
}
}  // namespace crux
