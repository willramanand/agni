#include "driver/SharedDependencies.hpp"

#include <algorithm>
#include <cstddef>
#include <string>
#include <utility>
#include <vector>

#include "base/Hash.hpp"
#include "cache/Manifest.hpp"
#include "cache/StdlibEligibility.hpp"
#include "driver/BuildIdentity.hpp"
#include "driver/CacheState.hpp"
#include "driver/CguArtifacts.hpp"
#include "driver/CoffCache.hpp"
#include "driver/FilePlan.hpp"
#include "driver/FileRequest.hpp"
#include "driver/LinkRuntime.hpp"
#include "driver/LinkStaging.hpp"
#include "link/CoffInspection.hpp"
#include "link/DevDeps.hpp"
#include "link/DevIndex.hpp"
#include "link/DevPartition.hpp"
#include "link/StdBundle.hpp"
#include "noop.hpp"
#include "partition/Partition.hpp"
#include "stage_timer.hpp"
#include "target.hpp"

namespace Agni {
DevDepsKeyInput SharedDependencyPlan::Key(bool include_runtime) const {
  DevDepsKeyInput key;
  key.m_Triple = file_plan.triple;
  key.m_Arch = file_plan.selected->arch;
  key.m_DebugName = file_plan.debug_name;
  key.m_LinkerIdentity = build_identity.request.toolchain.linker + "\n" +
                        build_identity.request.toolchain.environment;
  key.m_RuntimeFp = build_identity.runtime_fp;
  key.m_Int128Fp = build_identity.int128_fp;
  key.m_SystemLinks = runtime.system_links;

  key.m_IncludeRuntime = include_runtime;
  return key;
}

void SharedDependencyPlan::PrepareWindows(SharedDependencies& shared) const {
  const size_t cgu_count = cgus.m_Cgus.size();
  std::vector<CoffSymbolSummary> exe_summaries;
  bool exe_ok = true;
  for (size_t i = 0; i < cgu_count && exe_ok; ++i) {
    if (IsStdCacheEligible(program, cgus, i)) {
      continue;
    }
    CoffSymbolSummary sum;
    const std::string key_str = "o:" + ToHex(artifacts.digests[i]);
    if (!InspectCachedCoff(key_str, artifacts.objects[i], k_ObjectSizeLimit,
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
        cache_state.stat_index.RawFingerprintOf(archive, k_ObjectSizeLimit);
    const std::string key_str = raw_dig ? ("a:" + *raw_dig) : std::string();
    if (!InspectCachedCoff(key_str, archive, k_ObjectSizeLimit, true, sum)) {
      exe_ok = false;
    } else {
      exe_summaries.push_back(std::move(sum));
    }
  }
  if (exe_ok) {
    std::vector<size_t> cand_cgu_idx;
    std::vector<size_t> cand_vendor_idx;
    std::vector<std::string> vendor_digests(runtime.vendored.m_Archives.size());
    auto all_cand_key = Key(true);
    for (size_t i = 0; i < cgu_count; ++i) {
      if (!IsStdCacheEligible(program, cgus, i)) {
        continue;
      }
      cand_cgu_idx.push_back(i);
      all_cand_key.m_StdMembers.push_back(StdBundleMember{
          artifacts.keys[i], artifacts.digests[i], artifacts.objects[i]});
    }
    bool all_vendor_digests_ok = true;
    for (size_t v = 0; v < runtime.vendored.m_Archives.size(); ++v) {
      cand_vendor_idx.push_back(v);
      const auto raw_dig = cache_state.stat_index.RawFingerprintOf(
          runtime.vendored.m_Archives[v], k_ObjectSizeLimit);
      if (raw_dig) {
        vendor_digests[v] = *raw_dig;
        all_cand_key.m_VendorMembers.push_back(DevDepsVendorMember{
            runtime.vendored.m_Archives[v].filename().string(), *raw_dig,
            runtime.vendored.m_Archives[v]});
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
        cand.m_Kind = DevDepsCandidate::Kind::StdCgu;
        const std::string key_str = "o:" + ToHex(artifacts.digests[i]);
        cand.m_Eligible =
            InspectCachedCoff(key_str, artifacts.objects[i], k_ObjectSizeLimit,
                              false, cand.m_Symbols);
        candidates.push_back(std::move(cand));
      }
      const size_t vendor_start = candidates.size();
      for (const size_t v : cand_vendor_idx) {
        DevDepsCandidate cand;
        cand.m_Kind = DevDepsCandidate::Kind::VendorArchive;
        if (!vendor_digests[v].empty()) {
          cand.m_Eligible = InspectCachedCoff(
              "a:" + vendor_digests[v], runtime.vendored.m_Archives[v],
              k_ObjectSizeLimit, true, cand.m_Symbols);
        } else {
          cand.m_Eligible = false;
        }
        candidates.push_back(std::move(cand));
      }
      {
        DevDepsCandidate rt_cand;
        rt_cand.m_Kind = DevDepsCandidate::Kind::Runtime;
        rt_cand.m_Eligible = InspectCachedCoff(
            "rt:" + build_identity.runtime_fp, runtime.linked_runtime,
            k_ObjectSizeLimit, false, rt_cand.m_Symbols);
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
            key_in.m_StdMembers.push_back(
                StdBundleMember{artifacts.keys[cgu_i], artifacts.digests[cgu_i],
                                artifacts.objects[cgu_i]});
          } else if (k < vendor_start + cand_vendor_idx.size()) {
            const size_t v = cand_vendor_idx[k - vendor_start];
            key_in.m_VendorMembers.push_back(DevDepsVendorMember{
                runtime.vendored.m_Archives[v].filename().string(),
                vendor_digests[v], runtime.vendored.m_Archives[v]});
          }
          for (const auto& sym : candidates[k].m_Symbols.m_DefinedCode) {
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
  for (const auto& archive : runtime.vendored.m_Archives) {
    const auto raw_dig =
        cache_state.stat_index.RawFingerprintOf(archive, k_ObjectSizeLimit);
    if (!raw_dig) {
      all_digests_ok = false;
      break;
    }
    key_in.m_VendorMembers.push_back(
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
  shared.units.resize(cgus.m_Cgus.size(), false);
  shared.archives.resize(runtime.vendored.m_Archives.size(), false);
  if (file_plan.dev_shared_deps_active && use_persistent_link_cache &&
      !(windows_os && file_request.link_cpp)) {
    StageScope dev_deps_stage("dev_deps");
    if (windows_os) {
      PrepareWindows(shared);
    } else if (!runtime.vendored.m_Archives.empty()) {
      PrepareElf(shared);
    }
  }
  return shared;
}
}  // namespace Agni
