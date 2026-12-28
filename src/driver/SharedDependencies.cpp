#include "driver/SharedDependencies.hpp"

#include <algorithm>
#include <cstddef>
#include <iostream>
#include <string>
#include <string_view>
#include <unordered_set>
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
#include "model/Program.hpp"
#include "model/Unit.hpp"
#include "Noop.hpp"
#include "partition/Partition.hpp"
#include "StageTimer.hpp"
#include "Target.hpp"

namespace Agni
{
auto SharedDependencyPlan::Key(bool includeRuntime) const -> DevDepsKeyInput
{
    DevDepsKeyInput key;
    key.m_Triple = m_FilePlan.m_Triple;
    key.m_Arch = m_FilePlan.m_Selected->m_Arch;
    key.m_DebugName = m_FilePlan.m_DebugName;
    key.m_LinkerIdentity =
        m_BuildIdentity.m_Request.m_Toolchain.m_Linker + "\n" + m_BuildIdentity.m_Request.m_Toolchain.m_Environment;
    key.m_RuntimeFp = m_BuildIdentity.m_RuntimeFp;
    key.m_Int128Fp = m_BuildIdentity.m_Int128Fp;
    key.m_SystemLinks = m_Runtime.m_SystemLinks;

    key.m_IncludeRuntime = includeRuntime;
    key.m_OptLevel = m_FileRequest.m_OptLevel;
    return key;
}

void SharedDependencyPlan::PrepareWindows(SharedDependencies& shared) const
{
    const size_t k_CguCount = m_Cgus.m_Cgus.size();
    std::unordered_set<std::string> sharedDepPkgs(m_FileRequest.m_SharedDepPackages.begin(),
                                                  m_FileRequest.m_SharedDepPackages.end());
    const auto k_IsSharedDepCgu = [&](size_t i) -> bool
    {
        if (sharedDepPkgs.empty())
        {
            return false;
        }
        const auto& cgu = m_Cgus.m_Cgus[i];
        if (cgu.m_WholeProgram || cgu.m_Instances || cgu.m_Unit == 0 || cgu.m_Unit >= m_Program.m_Units.size())
        {
            return false;
        }
        const auto& unit = *m_Program.m_Units[cgu.m_Unit];
        return !unit.m_ShippedStd && !unit.m_PackageId.empty() && sharedDepPkgs.contains(unit.m_PackageId);
    };
    const auto k_IsDllCandidateCgu = [&](size_t i) -> bool
    {
        return IsStdCacheEligible(m_Program, m_Cgus, i) || k_IsSharedDepCgu(i);
    };
    std::string fallbackReason;
    std::vector<CoffSymbolSummary> exeSummaries;
    bool exeOk = true;
    for (size_t i = 0; i < k_CguCount && exeOk; ++i)
    {
        if (k_IsDllCandidateCgu(i))
        {
            continue;
        }
        CoffSymbolSummary sum;
        const std::string k_KeyStr = "o:" + ToHex(m_Artifacts.m_Digests[i]);
        if (!InspectCachedCoff(k_KeyStr, m_Artifacts.m_Objects[i], k_ObjectSizeLimit, false, sum))
        {
            exeOk = false;
            fallbackReason = "exe_coff_inspect_failed:" + m_Artifacts.m_Objects[i].filename().string();
        }
        else
        {
            exeSummaries.push_back(std::move(sum));
        }
    }
    for (const auto& archive : m_FileRequest.m_LinkArchives)
    {
        if (!exeOk)
        {
            break;
        }
        CoffSymbolSummary sum;
        const auto k_RawDig = m_CacheState.m_StatIndex.RawFingerprintOf(archive, k_ObjectSizeLimit);
        const std::string k_KeyStr = k_RawDig ? ("a:" + *k_RawDig) : std::string();
        if (!InspectCachedCoff(k_KeyStr, archive, k_ObjectSizeLimit, true, sum))
        {
            exeOk = false;
            fallbackReason = "archive_coff_inspect_failed:" + std::filesystem::path(archive).filename().string();
        }
        else
        {
            exeSummaries.push_back(std::move(sum));
        }
    }
    if (exeOk)
    {
        std::vector<size_t> candCguIdx;
        std::vector<size_t> candVendorIdx;
        std::vector<std::string> vendorDigests(m_Runtime.m_Vendored.m_Archives.size());
        auto allCandKey = Key(true);
        for (size_t i = 0; i < k_CguCount; ++i)
        {
            if (!k_IsDllCandidateCgu(i))
            {
                continue;
            }
            if (k_IsSharedDepCgu(i))
            {
                allCandKey.m_HasDepPackages = true;
            }
            candCguIdx.push_back(i);
            allCandKey.m_StdMembers.push_back(
                StdBundleMember{m_Artifacts.m_Keys[i], m_Artifacts.m_Digests[i], m_Artifacts.m_Objects[i]});
        }
        bool allVendorDigestsOk = true;
        for (size_t v = 0; v < m_Runtime.m_Vendored.m_Archives.size(); ++v)
        {
            candVendorIdx.push_back(v);
            const auto k_RawDig =
                m_CacheState.m_StatIndex.RawFingerprintOf(m_Runtime.m_Vendored.m_Archives[v], k_ObjectSizeLimit);
            if (k_RawDig)
            {
                vendorDigests[v] = *k_RawDig;
                allCandKey.m_VendorMembers.push_back(
                    DevDepsVendorMember{m_Runtime.m_Vendored.m_Archives[v].filename().string(), *k_RawDig,
                                        m_Runtime.m_Vendored.m_Archives[v]});
            }
            else
            {
                allVendorDigestsOk = false;
            }
        }
        if (allVendorDigestsOk)
        {
            shared.m_Result = TryDevDepsFastHitWindows(m_CacheState.k_Secret, allCandKey, exeSummaries,
                                                       m_FileRequest.m_CacheRoot, &m_CacheState.m_StatIndex);
        }
        if (shared.m_Result)
        {
            for (const size_t k_CguI : candCguIdx)
            {
                shared.m_Units[k_CguI] = true;
            }
            for (const size_t k_V : candVendorIdx)
            {
                shared.m_Archives[k_V] = true;
            }
        }
        else
        {
            std::vector<DevDepsCandidate> candidates;
            candidates.reserve(candCguIdx.size() + candVendorIdx.size() + 1);
            for (const size_t k_I : candCguIdx)
            {
                DevDepsCandidate cand;
                cand.m_Kind = k_IsSharedDepCgu(k_I) ? DevDepsCandidate::Kind::DepCgu : DevDepsCandidate::Kind::StdCgu;
                const std::string k_KeyStr = "o:" + ToHex(m_Artifacts.m_Digests[k_I]);
                cand.m_Eligible =
                    InspectCachedCoff(k_KeyStr, m_Artifacts.m_Objects[k_I], k_ObjectSizeLimit, false, cand.m_Symbols);
                candidates.push_back(std::move(cand));
            }
            const size_t k_VendorStart = candidates.size();
            for (const size_t k_V : candVendorIdx)
            {
                DevDepsCandidate cand;
                cand.m_Kind = DevDepsCandidate::Kind::VendorArchive;
                if (!vendorDigests[k_V].empty())
                {
                    cand.m_Eligible = InspectCachedCoff("a:" + vendorDigests[k_V], m_Runtime.m_Vendored.m_Archives[k_V],
                                                        k_ObjectSizeLimit, true, cand.m_Symbols);
                }
                else
                {
                    cand.m_Eligible = false;
                }
                candidates.push_back(std::move(cand));
            }
            {
                DevDepsCandidate rtCand;
                rtCand.m_Kind = DevDepsCandidate::Kind::Runtime;
                rtCand.m_Eligible = InspectCachedCoff("rt:" + m_BuildIdentity.m_RuntimeFp, m_Runtime.m_LinkedRuntime,
                                                      k_ObjectSizeLimit, false, rtCand.m_Symbols);
                candidates.push_back(std::move(rtCand));
            }
            DevDepsPartitionReport partReport;
            const auto k_Mask = PartitionDevDepsWindows(exeSummaries, candidates, &partReport);
            if (k_Mask.size() == candidates.size())
            {
                auto keyIn = Key(true);
                std::unordered_set<std::string_view> exeUndefs;
                if (partReport.m_UseReferencedExportsOnly)
                {
                    for (const auto& sum : exeSummaries)
                    {
                        for (const auto& sym : sum.m_Undefined)
                        {
                            exeUndefs.insert(sym);
                        }
                    }
                    for (size_t k = 0; k < candidates.size(); ++k)
                    {
                        if (!k_Mask[k])
                        {
                            for (const auto& sym : candidates[k].m_Symbols.m_Undefined)
                            {
                                exeUndefs.insert(sym);
                            }
                        }
                    }
                }
                std::vector<std::string> exportSyms;
                bool allInDll = allVendorDigestsOk;
                for (size_t k = 0; k < candidates.size(); ++k)
                {
                    if (!k_Mask[k])
                    {
                        allInDll = false;
                        continue;
                    }
                    if (k < k_VendorStart)
                    {
                        const size_t k_CguI = candCguIdx[k];
                        if (candidates[k].m_Kind == DevDepsCandidate::Kind::DepCgu)
                        {
                            keyIn.m_HasDepPackages = true;
                        }
                        keyIn.m_StdMembers.push_back(StdBundleMember{
                            m_Artifacts.m_Keys[k_CguI], m_Artifacts.m_Digests[k_CguI], m_Artifacts.m_Objects[k_CguI]});
                    }
                    else if (k < k_VendorStart + candVendorIdx.size())
                    {
                        const size_t k_V = candVendorIdx[k - k_VendorStart];
                        keyIn.m_VendorMembers.push_back(
                            DevDepsVendorMember{m_Runtime.m_Vendored.m_Archives[k_V].filename().string(),
                                                vendorDigests[k_V], m_Runtime.m_Vendored.m_Archives[k_V]});
                    }
                    for (const auto& sym : candidates[k].m_Symbols.m_DefinedCode)
                    {
                        if (IsExportableDevDepsSymbol(sym) &&
                            (!partReport.m_UseReferencedExportsOnly || exeUndefs.contains(sym)))
                        {
                            exportSyms.push_back(sym);
                        }
                    }
                }
                std::sort(exportSyms.begin(), exportSyms.end());
                exportSyms.erase(std::unique(exportSyms.begin(), exportSyms.end()), exportSyms.end());
                if (partReport.m_UseReferencedExportsOnly)
                {
                    Hasher expHash;
                    expHash.Update("agni-dev-deps-exports-1\n");
                    for (const auto& sym : exportSyms)
                    {
                        expHash.Update(sym).Update("\n");
                    }
                    keyIn.m_ExportListDigest = expHash.GetDigest();
                }
                if (partReport.m_ShardCount >= 2U)
                {
                    const auto k_Shards = ShardDevDepsWindows(candidates, k_Mask, k_DevDepsMaxExports);
                    if (k_Shards.size() >= 2U)
                    {
                        std::vector<DevDepsShardInput> shardInputs;
                        shardInputs.reserve(k_Shards.size());
                        for (const auto& shardIndices : k_Shards)
                        {
                            DevDepsShardInput si;
                            for (const size_t k_Idx : shardIndices)
                            {
                                if (k_Idx < k_VendorStart)
                                {
                                    const size_t k_CguI = candCguIdx[k_Idx];
                                    si.m_StdMembers.push_back(StdBundleMember{m_Artifacts.m_Keys[k_CguI],
                                                                              m_Artifacts.m_Digests[k_CguI],
                                                                              m_Artifacts.m_Objects[k_CguI]});
                                }
                                else if (k_Idx < k_VendorStart + candVendorIdx.size())
                                {
                                    const size_t k_V = candVendorIdx[k_Idx - k_VendorStart];
                                    si.m_VendorMembers.push_back(
                                        DevDepsVendorMember{m_Runtime.m_Vendored.m_Archives[k_V].filename().string(),
                                                            vendorDigests[k_V], m_Runtime.m_Vendored.m_Archives[k_V]});
                                }
                                else if (candidates[k_Idx].m_Kind == DevDepsCandidate::Kind::Runtime)
                                {
                                    si.m_IncludeRuntime = true;
                                }
                                for (const auto& sym : candidates[k_Idx].m_Symbols.m_DefinedCode)
                                {
                                    if (IsExportableDevDepsSymbol(sym))
                                    {
                                        si.m_ExportSymbols.push_back(sym);
                                    }
                                }
                            }
                            std::sort(si.m_ExportSymbols.begin(), si.m_ExportSymbols.end());
                            si.m_ExportSymbols.erase(std::unique(si.m_ExportSymbols.begin(), si.m_ExportSymbols.end()),
                                                     si.m_ExportSymbols.end());
                            shardInputs.push_back(std::move(si));
                        }
                        std::size_t spawnedShardLinkers = 0;
                        shared.m_Result = PrepareDevDepsShardedWindows(
                            m_CacheState.k_Secret, keyIn, shardInputs, m_Runtime.m_LinkedRuntime,
                            m_Runtime.m_LinkedInt128, m_Runtime.m_SystemLinkArgs, m_FileRequest.m_CacheRoot,
                            m_Staging.m_Path, &m_CacheState.m_StatIndex, m_LinkThreads, &spawnedShardLinkers);
                        m_Timings.m_Counters.m_ProcessesSpawned += spawnedShardLinkers;
                    }
                }
                else
                {
                    bool spawnedDllLinker = false;
                    shared.m_Result = PrepareDevDeps(
                        m_CacheState.k_Secret, keyIn, exportSyms, m_Runtime.m_LinkedRuntime, m_Runtime.m_LinkedInt128,
                        m_Runtime.m_SystemLinkArgs, m_FileRequest.m_CacheRoot, m_Staging.m_Path,
                        &m_CacheState.m_StatIndex, /*windowsOs=*/true, m_LinkThreads, &spawnedDllLinker);
                    if (spawnedDllLinker)
                    {
                        ++m_Timings.m_Counters.m_ProcessesSpawned;
                    }
                }
                if (shared.m_Result)
                {
                    for (size_t k = 0; k < k_VendorStart; ++k)
                    {
                        if (k_Mask[k])
                        {
                            shared.m_Units[candCguIdx[k]] = true;
                        }
                    }
                    for (size_t j = 0; j < candVendorIdx.size(); ++j)
                    {
                        if (k_Mask[k_VendorStart + j])
                        {
                            shared.m_Archives[candVendorIdx[j]] = true;
                        }
                    }
                    if (allInDll && !partReport.m_UseReferencedExportsOnly && partReport.m_ShardCount < 2U)
                    {
                        WriteDevDepsFastIndexWindows(m_CacheState.k_Secret, allCandKey, candidates,
                                                     m_FileRequest.m_CacheRoot);
                    }
                }
                else
                {
                    fallbackReason = "dll_link_or_cache_failed (in_dll=" + std::to_string(partReport.m_DllMembers) +
                                     ", shards=" + std::to_string(partReport.m_ShardCount) +
                                     ", exports=" + std::to_string(exportSyms.size()) + ")";
                }
            }
            else
            {
                fallbackReason =
                    "partition:" +
                    (partReport.m_FallbackReason.empty() ? std::string("unknown") : partReport.m_FallbackReason) +
                    " (candidates=" + std::to_string(candidates.size()) +
                    ", in_dll=" + std::to_string(partReport.m_DllMembers) +
                    ", exports=" + std::to_string(partReport.m_TotalExports) +
                    ", ref_exports=" + std::to_string(partReport.m_ReferencedExports) +
                    ", kicks=" + std::to_string(partReport.m_KickedRule1Data) + "/" +
                    std::to_string(partReport.m_KickedRule2NonExport) + "/" +
                    std::to_string(partReport.m_KickedRule3ExeDep) + "/" + std::to_string(partReport.m_KickedRule4Dup);
                if (!partReport.m_RuntimeKickDetail.empty())
                {
                    fallbackReason += ", rt_kick=" + partReport.m_RuntimeKickDetail;
                }
                if (!partReport.m_InitialKickSamples.empty())
                {
                    fallbackReason += ", samples=";
                    for (size_t si = 0; si < partReport.m_InitialKickSamples.size(); ++si)
                    {
                        if (si > 0)
                        {
                            fallbackReason += ';';
                        }
                        fallbackReason += partReport.m_InitialKickSamples[si];
                    }
                }
                fallbackReason += ')';
            }
        }
    }
    if (!shared.m_Result && !fallbackReason.empty() &&
        (m_FileRequest.m_DevSharedDepsFlag.value_or(false) || m_FilePlan.m_DevSharedDepsActive))
    {
        std::cerr << "note: --dev-shared-deps fell back to static linking (" << fallbackReason << ")\n";
    }
}
void SharedDependencyPlan::PrepareElf(SharedDependencies& shared) const
{
    // Linux ELF64: vendored C archives use STV_DEFAULT visibility and link
    // cleanly
    // into `libdevdeps-<key32>.so` with `-rpath=$ORIGIN` (both code and data via
    // PIC/GOT/copy-relocs).
    auto keyIn = Key(false);
    bool allDigestsOk = true;
    for (const auto& archive : m_Runtime.m_Vendored.m_Archives)
    {
        const auto k_RawDig = m_CacheState.m_StatIndex.RawFingerprintOf(archive, k_ObjectSizeLimit);
        if (!k_RawDig)
        {
            allDigestsOk = false;
            break;
        }
        keyIn.m_VendorMembers.push_back(DevDepsVendorMember{archive.filename().string(), *k_RawDig, archive});
    }
    if (allDigestsOk)
    {
        bool spawnedSoLinker = false;
        shared.m_Result =
            PrepareDevDeps(m_CacheState.k_Secret, keyIn, {}, {}, m_Runtime.m_LinkedInt128, m_Runtime.m_SystemLinkArgs,
                           m_FileRequest.m_CacheRoot, m_Staging.m_Path, &m_CacheState.m_StatIndex, /*windowsOs=*/false,
                           m_LinkThreads, &spawnedSoLinker);
        if (spawnedSoLinker)
        {
            ++m_Timings.m_Counters.m_ProcessesSpawned;
        }
        if (shared.m_Result)
        {
            std::fill(shared.m_Archives.begin(), shared.m_Archives.end(), true);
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

auto SharedDependencyPlan::Prepare(bool windowsOs, bool usePersistentLinkCache) const -> SharedDependencies
{
    SharedDependencies shared;
    shared.m_Units.resize(m_Cgus.m_Cgus.size(), false);
    shared.m_Archives.resize(m_Runtime.m_Vendored.m_Archives.size(), false);
    if (m_FilePlan.m_DevSharedDepsActive && usePersistentLinkCache && !(windowsOs && m_FileRequest.m_LinkCpp))
    {
        const StageScope k_DevDepsStage("dev_deps");
        if (windowsOs)
        {
            PrepareWindows(shared);
        }
        else if (!m_Runtime.m_Vendored.m_Archives.empty())
        {
            PrepareElf(shared);
        }
    }
    else if (m_FileRequest.m_DevSharedDepsFlag.value_or(false))
    {
        const char* reason = !m_FilePlan.m_DevSharedDepsActive        ? "inactive_for_build_profile_or_kind"
                             : !usePersistentLinkCache                ? "persistent_link_cache_disabled"
                             : (windowsOs && m_FileRequest.m_LinkCpp) ? "link_cpp_unsupported_on_windows"
                                                                      : "unavailable";
        std::cerr << "note: --dev-shared-deps fell back to static linking (" << reason << ")\n";
    }
    return shared;
}
} // namespace Agni
