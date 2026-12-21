#include "driver/ArtifactValidation.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <map>
#include <optional>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "base/concurrency/WorkerLimits.hpp"
#include "base/concurrency/WorkerPool.hpp"
#include "base/Digest.hpp"
#include "ffi/CHeader.hpp"
#include "cache/CguKeys.hpp"
#include "cache/Manifest.hpp"
#include "cache/ObjectStore.hpp"
#include "cache/Products.hpp"
#include "cache/StdlibCache.hpp"
#include "cache/StdlibEligibility.hpp"
#include "daemon/WarmProgram.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "diagnostics/Recovery.hpp"
#include "driver/BuildIdentity.hpp"
#include "driver/CacheState.hpp"
#include "driver/CguArtifacts.hpp"
#include "driver/FilePlan.hpp"
#include "driver/FileRequest.hpp"
#include "driver/PartitionStrategy.hpp"
#include "driver/SnapshotPlan.hpp"
#include "driver/WarmRecheck.hpp"
#include "link/DevDeps.hpp"
#include "link/VendorNotices.hpp"
#include "model/BodySummaries.hpp"
#include "model/Function.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/SummaryStale.hpp"
#include "model/Unit.hpp"
#include "noop.hpp"
#include "partition/Partition.hpp"
#include "platform/Environment.hpp"
#include "platform/FileStat.hpp"
#include "platform/Files.hpp"
#include "progress.hpp"
#include "target.hpp"

namespace Agni {
namespace {
namespace fs = std::filesystem;

struct ValidationPass final : ArtifactValidation {
  const size_t cgu_count = cgus.m_Cgus.size();
  const bool copying = cgus.m_CrossUnitInline;
  std::string cgu_explain;

  explicit ValidationPass(const ArtifactValidation& request)
      : ArtifactValidation(request) {}

  void ReadKeys(const CHeader& library_header, UnitInputs& unit_input) {
    artifacts.keys = CguKeys(
        cache_state.secret,
        {build_identity.compiler_identity, build_identity.llvm_identity,
         target_description_json(*file_plan.selected), file_plan.triple,
         file_plan.option, file_request.trace_resources, file_request.emit_llvm,
         file_plan.debug_name, file_plan.remap_text, file_plan.sanitize_key,
         file_plan.unsafe_checks_key,
         library_header.m_AbiSymbol.empty()
             ? file_request.library_kind
             : file_request.library_kind + " " + library_header.m_AbiSymbol,
         O2CgusName(GetO2Cgus()), file_request.test_build,
         file_request.bench_build, file_plan.lto_key, file_plan.backend_key},
        program, cgus, unit_input);
    // P2 b8: no manifest = no reuse and no early cutoff (its interface-keyed
    // entries are what a cutoff hits); the one this build writes starts fresh,
    // as a clean build's.
    if (cache_state.use_store && !file_request.no_incremental) {
      cache_state.manifest =
          ReadManifest(cache_state.secret, cache_state.manifest_file,
                       ManifestReadEntries(cgu_count));
    }

    if (copying) ReadCopies(unit_input);
  }
  void ReadCopies(UnitInputs& unit_input) {
    artifacts.base_keys = artifacts.keys;
    if (cache_state.use_store &&
        !file_request.no_incremental) {  // P2 b8: as the manifest
      cache_state.copy_records =
          Agni::ReadCopies(cache_state.secret, cache_state.copies_file,
                           CopiesSizeBound(cgu_count));
    }
    std::map<Digest, const CopyRecord*> by_base;
    if (cache_state.copy_records) {
      for (const auto& record : *cache_state.copy_records) {
        by_base.emplace(record.m_Base, &record);
      }
    }
    for (size_t i = 0; i < cgu_count; ++i) {
      if (const auto found = by_base.find(artifacts.base_keys[i]);
          found != by_base.end()) {
        artifacts.callees[i] = found->second->m_Callees;
        const size_t cgu_unit =
            (cgus.m_Cgus[i].m_WholeProgram || cgus.m_Cgus[i].m_Instances)
                ? SIZE_MAX
                : cgus.m_Cgus[i].m_Unit;
        artifacts.keys[i] =
            CopyKey(cache_state.secret, artifacts.base_keys[i], program, cgus,
                    *artifacts.callees[i], unit_input, cgu_unit);
      } else if (cache_state.use_store && !file_request.no_incremental &&
                 snapshots.std_cache && snapshots.std_cache->Enabled() &&
                 IsStdCacheEligible(program, cgus, i)) {
        if (auto std_callees =
                snapshots.std_cache->GetCallees(artifacts.base_keys[i])) {
          artifacts.callees[i] = std::move(*std_callees);
          const size_t cgu_unit =
              (cgus.m_Cgus[i].m_WholeProgram || cgus.m_Cgus[i].m_Instances)
                  ? SIZE_MAX
                  : cgus.m_Cgus[i].m_Unit;
          artifacts.keys[i] =
              CopyKey(cache_state.secret, artifacts.base_keys[i], program, cgus,
                      *artifacts.callees[i], unit_input, cgu_unit);
        }
      }
    }
  }
  void CheckStandardObjects(const std::vector<char>& present,
                            std::vector<ObjectReads>& reads,
                            std::vector<std::optional<FileDigest>>& std_hits) {
    // Phase 3A: on local miss for a `shipped_std` CGU, check the global stdlib
    // cache.
    if (cache_state.use_store && !file_request.no_incremental &&
        snapshots.std_cache && snapshots.std_cache->Enabled()) {
      std::vector<size_t> std_candidates;
      for (size_t i = 0; i < cgu_count; ++i) {
        if (present[i] == 0 && (!copying || artifacts.callees[i]) &&
            IsStdCacheEligible(program, cgus, i)) {
          std_candidates.push_back(i);
        }
      }
      if (!std_candidates.empty()) {
        const size_t std_workers =
            file_request.jobs
                ? std::min(file_request.jobs, std_candidates.size())
                : DefaultWorkers(std_candidates.size());
        RunPool(std_workers, std_candidates.size(), [&](size_t idx) {
          const size_t i = std_candidates[idx];
          std_hits[i] = snapshots.std_cache->MaterializeObject(
              artifacts.keys[i],
              cache_state.store.ObjectPath(artifacts.keys[i]),
              &reads[i].m_BytesStreamed);
          return true;
        });
      }
    }
  }
  void ResolveObjects(const std::map<Digest, const ManifestEntry*>& recorded,
                      const std::vector<char>& present,
                      std::vector<ObjectReads>& reads,
                      const std::vector<std::optional<FileDigest>>& std_hits) {
    // Test-only stale-cache mutant (P2 b8, --verify-incremental's RED proof):
    // AGNI_INTERNAL_CACHE_FAULT=stale-object reuses a missing CGU's object from
    // the previous build's entry at the same CGU index, as if its key had
    // missed the edit.
    const auto cache_fault = TryEnvironmentValue("AGNI_INTERNAL_CACHE_FAULT");
    const bool stale_fault =
        cache_fault && *cache_fault == std::optional<std::string>("stale-object");
    for (size_t i = 0; i < cgu_count; ++i) {
      const auto found = recorded.find(artifacts.keys[i]);
      if (present[i] != 0) {
        artifacts.reused[i] = true;
        artifacts.digests[i] = found->second->m_Digest;
        artifacts.sizes[i] = found->second->m_Size;
        artifacts.objects[i] = cache_state.store.ObjectPath(artifacts.keys[i]);
      } else if (std_hits[i]) {
        artifacts.reused[i] = true;
        artifacts.std_reused[i] = true;
        artifacts.digests[i] = std_hits[i]->m_Digest;
        artifacts.sizes[i] = std_hits[i]->m_Size;
        artifacts.objects[i] = cache_state.store.ObjectPath(artifacts.keys[i]);
      } else if (const ManifestEntry* old =
                     stale_fault && cache_state.manifest &&
                             i < cache_state.manifest->m_Cgus.size()
                         ? &cache_state.manifest->m_Cgus[i]
                         : nullptr;
                 old && cache_state.store.Get(old->m_Key, old->m_Digest, old->m_Size,
                                              nullptr, &reads[i])) {
        artifacts.reused[i] = true;
        artifacts.digests[i] = old->m_Digest;
        artifacts.sizes[i] = old->m_Size;
        artifacts.objects[i] = cache_state.store.ObjectPath(old->m_Key);
      } else {
        artifacts.misses.push_back(i);
      }
      if (artifacts.reused[i]) {
        timings.counters.object_bytes_reused += artifacts.sizes[i];
      }
      timings.counters.object_digest_hits += reads[i].m_DigestHit ? 1 : 0;
      timings.counters.object_bytes_streamed += reads[i].m_BytesStreamed;
    }
  }
  bool CheckObjects() {
    std::map<Digest, const ManifestEntry*> recorded;
    if (cache_state.manifest) {
      for (const auto& entry : cache_state.manifest->m_Cgus) {
        recorded.emplace(entry.m_Key, &entry);
      }
    }
    // Every reused object is verified against its MAC'd record (with stat-index
    // fast path under 2s racily-clean guard); P2 b1: verified on the pool (-j)
    // in CGU order.
    std::vector<const ManifestEntry*> entries(cgu_count, nullptr);
    for (size_t i = 0; i < cgu_count; ++i) {
      const auto found = recorded.find(artifacts.keys[i]);
      // P2 a4: a copying CGU reuses only under the key of its recorded callees.
      entries[i] = found == recorded.end() || (copying && !artifacts.callees[i])
                       ? nullptr
                       : found->second;
    }
    std::vector<char> present(cgu_count, 0);
    // Each worker writes only its own slot. A global std lookup can follow a
    // local miss.
    std::vector<ObjectReads> reads(cgu_count);
    RunPool(file_request.jobs ? std::min(file_request.jobs, cgu_count)
                              : DefaultWorkers(cgu_count),
            cgu_count, [&](size_t i) {
              present[i] = entries[i] &&
                                   cache_state.store.Get(
                                       artifacts.keys[i], entries[i]->m_Digest,
                                       entries[i]->m_Size,
                                       &cache_state.stat_index, &reads[i])
                               ? 1
                               : 0;
              return true;
            });

    std::vector<std::optional<FileDigest>> std_hits(cgu_count);
    CheckStandardObjects(present, reads, std_hits);
    ResolveObjects(recorded, present, reads, std_hits);
    auto cgu_label = [&](size_t idx) {
      const auto& cgu = cgus.m_Cgus[idx];
      std::string name = cgu.m_WholeProgram   ? std::string("<program>")
                         : cgu.m_StdInstances ? std::string("<std-instances>")
                         : cgu.m_Instances ? std::string("<instances>")
                                         : program.m_Units[cgu.m_Unit]->m_Module.m_Name;
      if (cgu.m_Buckets > 1) {
        name += '#' + std::to_string(cgu.m_Bucket);
      }
      return name;
    };
    if (!artifacts.misses.empty() || !cache_state.manifest) {
      if (file_request.explain_cache) {
        for (size_t i = 0; i < cgu_count; ++i) {
          if (artifacts.std_reused[i]) {
            cgu_explain += "[cache] cgu " + std::to_string(i) + " (" +
                           cgu_label(i) + ") reused from global stdlib cache\n";
          }
        }
        if (file_request.no_incremental) {
          cgu_explain += "[cache] cgu cache bypassed (--no-incremental)\n";
        } else if (!cache_state.use_store) {
          cgu_explain +=
              "[cache] cgu cache disabled (emit-llvm or fault injection)\n";
        } else if (!cache_state.manifest) {
          cgu_explain += "[cache] no cgu manifest (rebuilding " +
                         std::to_string(artifacts.misses.size()) + " of " +
                         std::to_string(cgu_count) + " cgus)\n";
        } else {
          for (const size_t i : artifacts.misses) {
            if (copying && !artifacts.callees[i]) {
              cgu_explain += "[cache] cgu " + std::to_string(i) + " (" +
                             cgu_label(i) +
                             ") copy callees changed (no copy record)\n";
            } else if (recorded.find(artifacts.keys[i]) == recorded.end()) {
              cgu_explain += "[cache] cgu " + std::to_string(i) + " (" +
                             cgu_label(i) + ") key miss" +
                             (copying ? " or copy callees changed\n" : "\n");
            } else {
              cgu_explain += "[cache] cgu " + std::to_string(i) + " (" +
                             cgu_label(i) + ") store object missing/corrupt\n";
            }
          }
        }
      }
      return false;
    }

    return true;
  }
  bool CheckProducts(bool require_notices) {
    // Every object reused: the executable is current only if its record (link
    // identity, these keys in link order, its bytes) is the one the manifest
    // vouches for. A deleted PDB of a Windows debug build relinks (H1.3a), as
    // does a deleted import library of a Windows DLL (RF2.a2).
    const auto record =
        ExecutableRecord(cache_state.secret, build_identity.link_identity,
                         artifacts.keys, file_request.output);
    const bool exe_match =
        record && DigestEqual(*record, cache_state.manifest->m_Executable);
    const bool lib_missing =
        library_products_missing(*file_plan.selected, file_request.library_kind,
                                 "", file_plan.debug_name, file_request.output);
    const bool san_missing = sanitizer_runtime_missing(
        *file_plan.selected, file_request.sanitize, file_request.output);
    std::error_code notices_ec;
    const bool notices_missing =
        require_notices &&
        !fs::is_regular_file(ThirdPartyNoticesPath(file_request.output),
                             notices_ec);
    bool dev_deps_missing = false;
    if (file_plan.dev_shared_deps_active) {
      if (auto ok = TryRequireNoLinks(cache, fs::path("dev-deps-sidecar"),
                                      "dev-deps sidecar");
          !ok) {
        Source& root_source = *program.m_Units[0]->m_Source;
        RecordFailure(root_source, Diagnostic{"E9000", ok.error(), {0, 0},
                                              root_source.Locate({0, 0})});
        return false;
      }
      dev_deps_missing =
          true;  // Fail closed unless MAC-verified sidecar & runtime match.
      if (QueryFileStat(cache_state.dev_deps_sidecar_file)) {
        const auto sc = ReadBounded(cache_state.dev_deps_sidecar_file, 512);
        if (sc.m_Status == BoundedRead::Status::Ok) {
          if (const auto parsed =
                  parse_dev_deps_sidecar(cache_state.secret, sc.m_Text)) {
            if (!parsed->has_runtime) {
              dev_deps_missing = false;
            } else {
              const fs::path rt_file =
                  file_request.output.parent_path() / parsed->filename;
              std::error_code rt_ec;
              const auto st = fs::symlink_status(rt_file, rt_ec);
              if (!rt_ec && fs::is_regular_file(st) && !fs::is_symlink(st)) {
                if (const auto rt_dig = cache_state.stat_index.ProductDigestOf(
                        rt_file, k_DevDepsMaxBytes);
                    rt_dig && rt_dig->m_Size == parsed->digest.m_Size &&
                    DigestEqual(rt_dig->m_Digest, parsed->digest.m_Digest)) {
                  cache_state.placed_dev_deps_runtime = rt_file;
                  cache_state.placed_dev_deps_digest = *rt_dig;
                  dev_deps_missing = false;
                }
              }
            }
          }
        }
      }
    }
    const bool full_hit = exe_match && !lib_missing && !san_missing &&
                          !notices_missing && !dev_deps_missing;
    if (file_request.explain_cache) {
      if (full_hit) {
        cgu_explain +=
            "[cache] all " + std::to_string(cgu_count) + " cgus reused\n";
      } else if (!exe_match) {
        cgu_explain +=
            "[cache] link identity or output binary changed (relinking)\n";
      } else if (lib_missing) {
        cgu_explain += "[cache] library side product missing (relinking)\n";
      } else if (san_missing) {
        cgu_explain += "[cache] sanitizer runtime missing (relinking)\n";
      } else if (notices_missing) {
        cgu_explain += "[cache] third-party notices missing (relinking)\n";
      } else if (dev_deps_missing) {
        cgu_explain +=
            "[cache] dev-shared-deps runtime library missing (relinking)\n";
      }
    }
    return full_hit;
  }
  [[nodiscard]] std::expected<void, SummaryStale> CheckSummaries(
      const BodySummaries* summaries, const WarmRecheck& warm) const {
    // P2 b4: a skipped unit has no checked plain bodies to lower; its CGUs must
    // all hit.
    if (summaries) {
      for (const auto i : artifacts.misses) {
        // P2 b7: an instance CGU lowers generic bodies, which are always
        // checked.
        const auto& cgu = cgus.m_Cgus[i];
        if (cgu.m_WholeProgram ||
            (!cgu.m_Instances && summaries->Skips(cgu.m_Unit))) {
          return std::unexpected(SummaryStale{});
        }
      }
      timings.counters.units_summarized = summaries->m_SkippedUnits;
      for (const auto& unit : program.m_Units) {
        for (const auto& f : unit->m_Module.m_Functions) {
          timings.counters.bodies_unparsed += f.m_LazyBody.m_End != 0 ? 1 : 0;
        }
      }
    } else if (warm.reused && warm.cached) {
      for (const auto i : artifacts.misses) {
        const auto& cgu = cgus.m_Cgus[i];
        if (cgu.m_WholeProgram ||
            (!cgu.m_Instances &&
             cgu.m_Unit < warm.cached->m_UnitHadSkippedBodies.size() &&
             warm.cached->m_UnitHadSkippedBodies[cgu.m_Unit])) {
          return std::unexpected(SummaryStale{});
        }
      }
    }
    if (file_request.explain_cache) {
      const progress::Hold quiet;
      std::cerr << cgu_explain << timings.counters.explain_objects();
    }
    return {};
  }
};
}  // namespace

std::expected<bool, SummaryStale> ArtifactValidation::Run(
    const CHeader& library_header, UnitInputs& unit_input, bool require_notices,
    const BodySummaries* summaries, const WarmRecheck& warm) const {
  ValidationPass pass(*this);
  const bool hit = timings.measure("artifact_validation", [&] {
    pass.ReadKeys(library_header, unit_input);
    return pass.CheckObjects() && pass.CheckProducts(require_notices);
  });
  if (const auto checked = pass.CheckSummaries(summaries, warm); !checked) {
    return std::unexpected(checked.error());
  }
  return hit;
}
}  // namespace Agni
