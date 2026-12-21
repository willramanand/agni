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
#include "Daemon.hpp"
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

namespace Agni
{
namespace Fs = std::filesystem;
void PublishBuiltObjects(const Program& program, const Partition& cgus, const SnapshotPlan& snapshots,
                         const CacheState& cacheState, CguArtifacts& artifacts, size_t jobs)
{
    const bool k_Copying = cgus.m_CrossUnitInline;
    // Built objects go to the store (D40) before the link; one that cannot be
    // stored
    // is linked from staging.
    if (cacheState.k_UseStore)
    {
        for (const size_t k_Cgu : artifacts.m_Misses)
        {
            artifacts.m_Objects[k_Cgu] = cacheState.k_Store.Put(artifacts.m_Keys[k_Cgu], artifacts.m_Objects[k_Cgu],
                                                                artifacts.m_Digests[k_Cgu], artifacts.m_Sizes[k_Cgu]);
        }
        // Phase 3A: best-effort atomic publish of freshly built `shipped_std` CGUs
        // into the global shared stdlib cache (never user/project units).
        if (snapshots.m_StdCache && snapshots.m_StdCache->Enabled())
        {
            std::unordered_set<const Function*> stdInstanceFns;
            if (k_Copying)
            {
                for (const auto& c : cgus.m_Cgus)
                {
                    if (c.m_StdInstances)
                    {
                        for (const auto& cf : c.m_Fns)
                        {
                            stdInstanceFns.insert(cf.m_Function);
                        }
                    }
                }
            }
            const auto k_CalleesPureStd = [&](size_t cguIdx)
            {
                if (!k_Copying || !artifacts.m_Callees[cguIdx])
                {
                    return true;
                }
                for (const auto& entry : *artifacts.m_Callees[cguIdx])
                {
                    const auto k_Name = DecodeCrossUnitCallee(entry).m_Name;
                    const auto k_Fit = cgus.m_Functions.find(k_Name);
                    if (k_Fit == cgus.m_Functions.end())
                    {
                        return false;
                    }
                    if (k_Fit->second->m_Instance && !stdInstanceFns.contains(k_Fit->second))
                    {
                        return false;
                    }
                    const auto k_Uit = cgus.m_FunctionUnits.find(k_Fit->second);
                    if (k_Uit == cgus.m_FunctionUnits.end() || k_Uit->second == 0 ||
                        k_Uit->second >= program.m_Units.size() || !program.m_Units[k_Uit->second]->m_ShippedStd)
                    {
                        return false;
                    }
                }
                return true;
            };
            std::vector<size_t> stdBuilt;
            for (const size_t k_Cgu : artifacts.m_Misses)
            {
                if (IsStdCacheEligible(program, cgus, k_Cgu) && k_CalleesPureStd(k_Cgu))
                {
                    stdBuilt.push_back(k_Cgu);
                }
            }
            if (!stdBuilt.empty())
            {
                const size_t k_PubWorkers = jobs ? std::min(jobs, stdBuilt.size()) : DefaultWorkers(stdBuilt.size());
                (void)RunPool(k_PubWorkers, stdBuilt.size(),
                              [&](size_t idx)
                              {
                                  const size_t k_Cgu = stdBuilt[idx];
                                  snapshots.m_StdCache->PublishObject(
                                      artifacts.m_Keys[k_Cgu], artifacts.m_Objects[k_Cgu], artifacts.m_Sizes[k_Cgu]);
                                  if (k_Copying && artifacts.m_Callees[k_Cgu])
                                  {
                                      snapshots.m_StdCache->PublishCallees(artifacts.m_BaseKeys[k_Cgu],
                                                                           *artifacts.m_Callees[k_Cgu]);
                                  }
                                  return true;
                              });
            }
        }
    }
}
auto PublishObjectManifest(const Partition& cgus, const CacheState& cacheState, const CguArtifacts& artifacts,
                           const Digest& executable) -> std::expected<void, std::string>
{
    const size_t k_CguCount = cgus.m_Cgus.size();
    // Written last (D40): it vouches only for objects already in the store and
    // the
    // executable already published; an interrupted build leaves the old manifest,
    // whose records then fail verification and only cause rebuilds. Test hook
    // (P1c 14c): die here like a killed build, no cleanup (staging stays).
    const auto k_CacheFault = TryEnvironmentValue("AGNI_INTERNAL_CACHE_FAULT");
    if (!daemon_is_server_process() && k_CacheFault && *k_CacheFault == "before-manifest")
    {
        std::fflush(nullptr);
        std::_Exit(75);
    }
    if (cgus.m_CrossUnitInline)
    {
        // P2 a4: before the manifest whose copy_key entries it steers to (a build
        // cut off between the two only misses: a record never vouches for an
        // object).
        std::vector<CopyRecord> current;
        current.reserve(k_CguCount);
        for (size_t i = 0; i < k_CguCount; ++i)
        {
            if (const auto& callees = artifacts.m_Callees[i])
            {
                current.push_back({artifacts.m_BaseKeys[i], *callees});
            }
        }
        const auto k_Next =
            NextCopies(current, cacheState.m_CopyRecords ? &*cacheState.m_CopyRecords : nullptr, k_CguCount);
        if (k_Next)
        {
            if (auto wr = TryReplaceFileContents(cacheState.k_CopiesFile, FormatCopies(cacheState.k_Secret, *k_Next));
                !wr)
            {
                return std::unexpected(wr.error());
            }
        }
        else
        {
            std::error_code ignored;
            Fs::remove(cacheState.k_CopiesFile, ignored);
            std::cerr << k_ToolName << ": note: the build cache copy records of " << k_CguCount
                      << " code generation units exceed " << CopiesSizeBound(k_CguCount)
                      << " bytes; their objects are not reused\n";
        }
    }
    std::vector<ManifestEntry> current;
    current.reserve(k_CguCount);
    for (size_t i = 0; i < k_CguCount; ++i)
    {
        current.push_back({artifacts.m_Keys[i], artifacts.m_Digests[i], artifacts.m_Sizes[i]});
    }
    // The test-only AGNI_INTERNAL_MANIFEST_ENTRY_LIMIT lowers the bound, so the
    // not-written branch below runs on a small program.
    static const size_t k_EntryLimit = ReadLoweredLimit("AGNI_INTERNAL_MANIFEST_ENTRY_LIMIT", k_ManifestEntryLimit);
    const auto k_Text = k_CguCount > k_EntryLimit
                            ? std::nullopt
                            : FormatManifest(cacheState.k_Secret,
                                             NextManifest(current, executable,
                                                          cacheState.m_Manifest ? &*cacheState.m_Manifest : nullptr));
    if (k_Text)
    {
        if (auto wr = TryReplaceFileContents(cacheState.k_ManifestFile, *k_Text); !wr)
        {
            return std::unexpected(wr.error());
        }
    }
    else
    {
        // Over manifest_entry_limit CGUs no manifest can be read back: the stale
        // one is removed (it can only cause misses) and every build of this program
        // rebuilds.
        std::error_code ignored;
        Fs::remove(cacheState.k_ManifestFile, ignored);
        std::fprintf(stderr,
                     "%s: note: %zu code generation units exceed the build cache "
                     "manifest limit (%zu); no objects are reused for this program\n",
                     std::string(k_ToolName).c_str(), k_CguCount, k_EntryLimit);
    }
    return {};
}
} // namespace Agni
