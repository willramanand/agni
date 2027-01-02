#include "driver/ArtifactValidation.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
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
#include "cache/CguKeyDelta.hpp"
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
#include "link/AndroidLinkPlan.hpp"
#include "link/CrossLinkPlan.hpp"
#include "link/DevDeps.hpp"
#include "link/ElfInspection.hpp"
#include "link/VendorNotices.hpp"
#include "model/BodySummaries.hpp"
#include "model/Function.hpp"
#include "model/Interface.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/SummaryStale.hpp"
#include "model/Unit.hpp"
#include "Noop.hpp"
#include "partition/Partition.hpp"
#include "platform/Environment.hpp"
#include "platform/FileStat.hpp"
#include "platform/Files.hpp"
#include "Progress.hpp"
#include "StageTimer.hpp"
#include "Target.hpp"

namespace Agni
{
namespace
{
namespace Fs = std::filesystem;

struct ValidationPass final : ArtifactValidation
{
    const size_t k_CguCount = m_Cgus.m_Cgus.size();
    const bool k_Copying = m_Cgus.m_CrossUnitInline;
    std::string m_CguExplain;
    Fs::path m_PendingDeltaFile;
    std::optional<CguKeyDeltaCache> m_PendingDelta;

    explicit ValidationPass(const ArtifactValidation& request) : ArtifactValidation(request)
    {
    }

    void ReadKeys(const CHeader& libraryHeader, UnitInputs& unitInput, bool isRetry)
    {
        const CguKeyContext k_KeyContext{m_BuildIdentity.m_CompilerIdentity,
                                         m_BuildIdentity.m_LlvmIdentity,
                                         TargetDescriptionJson(*m_FilePlan.m_Selected),
                                         m_FilePlan.m_Triple,
                                         m_FilePlan.m_Option,
                                         m_FileRequest.m_TraceResources,
                                         m_FileRequest.m_EmitLlvm,
                                         m_FilePlan.m_DebugName,
                                         m_FilePlan.m_RemapText,
                                         m_FilePlan.m_SanitizeKey,
                                         m_FilePlan.m_UnsafeChecksKey,
                                         libraryHeader.m_AbiSymbol.empty()
                                             ? m_FileRequest.m_LibraryKind
                                             : m_FileRequest.m_LibraryKind + " " + libraryHeader.m_AbiSymbol,
                                         O2CgusName(GetO2Cgus()),
                                         m_FileRequest.m_TestBuild,
                                         m_FileRequest.m_BenchBuild,
                                         m_FileRequest.m_TestFilter,
                                         m_FilePlan.m_LtoKey,
                                         m_FilePlan.m_BackendKey};
        const CguKeyDeltaMode k_DeltaMode = ResolveCguKeyDeltaMode();
        const Fs::path k_DeltaFile = m_CacheState.k_ManifestFile.parent_path() / "cgu-key-delta.v1";
        if (m_CacheState.k_UseStore && !m_FileRequest.m_NoIncremental && k_DeltaMode != CguKeyDeltaMode::Off)
        {
            const auto k_PrevDelta = isRetry ? std::nullopt : ReadCguKeyDelta(m_CacheState.k_Secret, k_DeltaFile);
            CguKeyDeltaCache nextDelta;
            CguKeyDeltaStats deltaStats;
            m_Artifacts.m_Keys =
                CguKeysDelta(m_CacheState.k_Secret, k_KeyContext, m_Program, m_Cgus, unitInput,
                             k_PrevDelta ? &*k_PrevDelta : nullptr, k_DeltaMode, &nextDelta, &deltaStats);
            m_Timings.m_Generics.m_KeysRecomputed += deltaStats.m_Recomputed;
            m_Timings.m_Generics.m_KeysDeltaReused += deltaStats.m_Reused;
            if (deltaStats.m_VerifyMismatch)
            {
                if (!m_Program.m_Units.empty() && m_Program.m_Units[0]->m_Source)
                {
                    Source& rootSource = *m_Program.m_Units[0]->m_Source;
                    RecordFailure(rootSource, Diagnostic{"E9000",
                                                         "cgu key delta verify mismatch at cgu " +
                                                             std::to_string(deltaStats.m_MismatchIndex),
                                                         {0, 0},
                                                         rootSource.Locate({0, 0})});
                }
                return;
            }
            m_PendingDeltaFile = k_DeltaFile;
            m_PendingDelta = std::move(nextDelta);
            if (m_FileRequest.m_ExplainCache && deltaStats.m_Reused > 0)
            {
                m_CguExplain += "[cache] cgu_keys_reused=" + std::to_string(deltaStats.m_Reused) +
                                " cgu_keys_recomputed=" + std::to_string(deltaStats.m_Recomputed) + '\n';
            }
        }
        else
        {
            m_Artifacts.m_Keys = CguKeys(m_CacheState.k_Secret, k_KeyContext, m_Program, m_Cgus, unitInput);
            m_Timings.m_Generics.m_KeysRecomputed += static_cast<uint64_t>(m_Artifacts.m_Keys.size());
        }
        // P2 b8: no manifest = no reuse and no early cutoff (its interface-keyed
        // entries are what a cutoff hits); the one this build writes starts fresh,
        // as a clean build's.
        if (m_CacheState.k_UseStore && !m_FileRequest.m_NoIncremental)
        {
            m_CacheState.m_Manifest =
                ReadManifest(m_CacheState.k_Secret, m_CacheState.k_ManifestFile, ManifestReadEntries(k_CguCount));
        }

        if (k_Copying)
        {
            ReadCopies(unitInput);
        }
    }
    void ReadCopies(UnitInputs& unitInput)
    {
        const StageScope k_CopyScope("artifact_validation.copy_keys");
        m_Artifacts.m_BaseKeys = m_Artifacts.m_Keys;
        if (m_CacheState.k_UseStore && !m_FileRequest.m_NoIncremental)
        { // P2 b8: as the manifest
            m_CacheState.m_CopyRecords =
                Agni::ReadCopies(m_CacheState.k_Secret, m_CacheState.k_CopiesFile, CopiesSizeBound(k_CguCount));
        }
        std::map<Digest, const CopyRecord*> byBase;
        if (m_CacheState.m_CopyRecords)
        {
            for (const auto& record : *m_CacheState.m_CopyRecords)
            {
                byBase.emplace(record.m_Base, &record);
            }
        }
        // Populate callee lists first (cheap map/cache lookup), then precompute
        // all surface split hashes/keys and UnitInputs before running CopyKey in parallel!
        std::vector<size_t> toKey;
        toKey.reserve(k_CguCount);
        for (size_t i = 0; i < k_CguCount; ++i)
        {
            if (const auto k_Found = byBase.find(m_Artifacts.m_BaseKeys[i]); k_Found != byBase.end())
            {
                m_Artifacts.m_Callees[i] = k_Found->second->m_Callees;
                toKey.push_back(i);
            }
            else if (m_CacheState.k_UseStore && !m_FileRequest.m_NoIncremental && m_Snapshots.m_StdCache &&
                     m_Snapshots.m_StdCache->Enabled() && IsStdCacheEligible(m_Program, m_Cgus, i))
            {
                if (auto stdCallees = m_Snapshots.m_StdCache->GetCallees(m_Artifacts.m_BaseKeys[i]))
                {
                    m_Artifacts.m_Callees[i].emplace(std::move(*stdCallees));
                    toKey.push_back(i);
                }
            }
        }
        if (toKey.empty())
        {
            return;
        }
        const size_t k_Workers =
            m_FileRequest.m_Jobs ? std::min(m_FileRequest.m_Jobs, toKey.size()) : DefaultWorkers(toKey.size());
        if (const auto k_Precomputed = PrecomputeInterfaceSurfaces(m_Program, k_Workers); !k_Precomputed)
        {
            std::fprintf(stderr, "internal error: %s\n", k_Precomputed.error().c_str());
            std::fflush(stderr);
            std::abort();
        }
        for (size_t u = 0; u < m_Program.m_Units.size(); ++u)
        {
            (void)unitInput(u);
        }
        if (k_Workers <= 1 || toKey.size() < 4)
        {
            CopyKeyMemo copyMemo;
            for (const size_t k_I : toKey)
            {
                const auto& callees = m_Artifacts.m_Callees[k_I];
                if (!callees.has_value())
                {
                    continue;
                }
                const size_t k_CguUnit = (m_Cgus.m_Cgus[k_I].m_WholeProgram || m_Cgus.m_Cgus[k_I].m_Instances)
                                             ? SIZE_MAX
                                             : m_Cgus.m_Cgus[k_I].m_Unit;
                m_Artifacts.m_Keys[k_I] = CopyKey(m_CacheState.k_Secret, m_Artifacts.m_BaseKeys[k_I], m_Program, m_Cgus,
                                                  *callees, unitInput, k_CguUnit, copyMemo);
            }
        }
        else
        {
            // Partition toKey into k_Workers contiguous chunks so each worker reuses
            // one CopyKeyMemo across all CGUs in its chunk with zero contention!
            const size_t k_ChunkCount = std::min(k_Workers, toKey.size());
            RunPool(k_ChunkCount, k_ChunkCount,
                    [&](size_t w)
                    {
                        const size_t k_Begin = (toKey.size() * w) / k_ChunkCount;
                        const size_t k_End = (toKey.size() * (w + 1)) / k_ChunkCount;
                        CopyKeyMemo copyMemo;
                        for (size_t idx = k_Begin; idx < k_End; ++idx)
                        {
                            const size_t k_I = toKey[idx];
                            const auto& callees = m_Artifacts.m_Callees[k_I];
                            if (!callees.has_value())
                            {
                                continue;
                            }
                            const size_t k_CguUnit =
                                (m_Cgus.m_Cgus[k_I].m_WholeProgram || m_Cgus.m_Cgus[k_I].m_Instances)
                                    ? SIZE_MAX
                                    : m_Cgus.m_Cgus[k_I].m_Unit;
                            m_Artifacts.m_Keys[k_I] =
                                CopyKey(m_CacheState.k_Secret, m_Artifacts.m_BaseKeys[k_I], m_Program, m_Cgus, *callees,
                                        unitInput, k_CguUnit, copyMemo);
                        }
                        return true;
                    });
        }
    }
    void CheckStandardObjects(const std::vector<char>& present, std::vector<ObjectReads>& reads,
                              std::vector<std::optional<FileDigest>>& stdHits)
    {
        // Phase 3A: on local miss for a `shipped_std` CGU, check the global stdlib
        // cache.
        if (m_CacheState.k_UseStore && !m_FileRequest.m_NoIncremental && m_Snapshots.m_StdCache &&
            m_Snapshots.m_StdCache->Enabled())
        {
            std::vector<size_t> stdCandidates;
            for (size_t i = 0; i < k_CguCount; ++i)
            {
                if (present[i] == 0 && (!k_Copying || m_Artifacts.m_Callees[i]) &&
                    IsStdCacheEligible(m_Program, m_Cgus, i))
                {
                    stdCandidates.push_back(i);
                }
            }
            if (!stdCandidates.empty())
            {
                const size_t k_StdWorkers = m_FileRequest.m_Jobs ? std::min(m_FileRequest.m_Jobs, stdCandidates.size())
                                                                 : DefaultWorkers(stdCandidates.size());
                RunPool(k_StdWorkers, stdCandidates.size(),
                        [&](size_t idx)
                        {
                            const size_t k_I = stdCandidates[idx];
                            stdHits[k_I] = m_Snapshots.m_StdCache->MaterializeObject(
                                m_Artifacts.m_Keys[k_I], m_CacheState.k_Store.ObjectPath(m_Artifacts.m_Keys[k_I]),
                                &reads[k_I].m_BytesStreamed);
                            return true;
                        });
            }
        }
    }
    void ResolveObjects(const std::map<Digest, const ManifestEntry*>& recorded, const std::vector<char>& present,
                        std::vector<ObjectReads>& reads, const std::vector<std::optional<FileDigest>>& stdHits)
    {
        // Test-only stale-cache mutant (P2 b8, --verify-incremental's RED proof):
        // AGNI_INTERNAL_CACHE_FAULT=stale-object reuses a missing CGU's object from
        // the previous build's entry at the same CGU index, as if its key had
        // missed the edit.
        const auto k_CacheFault = TryEnvironmentValue("AGNI_INTERNAL_CACHE_FAULT");
        const bool k_StaleFault = k_CacheFault && *k_CacheFault == std::optional<std::string>("stale-object");
        for (size_t i = 0; i < k_CguCount; ++i)
        {
            const auto k_Found = recorded.find(m_Artifacts.m_Keys[i]);
            if (present[i] != 0)
            {
                m_Artifacts.m_Reused[i] = true;
                m_Artifacts.m_Digests[i] = k_Found->second->m_Digest;
                m_Artifacts.m_Sizes[i] = k_Found->second->m_Size;
                m_Artifacts.m_Objects[i] = m_CacheState.k_Store.ObjectPath(m_Artifacts.m_Keys[i]);
            }
            else if (const auto& stdHit = stdHits[i])
            {
                m_Artifacts.m_Reused[i] = true;
                m_Artifacts.m_StdReused[i] = true;
                m_Artifacts.m_Digests[i] = stdHit->m_Digest;
                m_Artifacts.m_Sizes[i] = stdHit->m_Size;
                m_Artifacts.m_Objects[i] = m_CacheState.k_Store.ObjectPath(m_Artifacts.m_Keys[i]);
            }
            else if (const ManifestEntry* old =
                         k_StaleFault && m_CacheState.m_Manifest && i < m_CacheState.m_Manifest->m_Cgus.size()
                             ? &m_CacheState.m_Manifest->m_Cgus[i]
                             : nullptr;
                     old && m_CacheState.k_Store.Get(old->m_Key, old->m_Digest, old->m_Size, nullptr, &reads[i]))
            {
                m_Artifacts.m_Reused[i] = true;
                m_Artifacts.m_Digests[i] = old->m_Digest;
                m_Artifacts.m_Sizes[i] = old->m_Size;
                m_Artifacts.m_Objects[i] = m_CacheState.k_Store.ObjectPath(old->m_Key);
            }
            else
            {
                m_Artifacts.m_Misses.push_back(i);
            }
            if (m_Artifacts.m_Reused[i])
            {
                m_Timings.m_Counters.m_ObjectBytesReused += m_Artifacts.m_Sizes[i];
            }
            m_Timings.m_Counters.m_ObjectDigestHits += reads[i].m_DigestHit ? 1 : 0;
            m_Timings.m_Counters.m_ObjectBytesStreamed += reads[i].m_BytesStreamed;
        }
    }
    auto CheckObjects() -> bool
    {
        std::map<Digest, const ManifestEntry*> recorded;
        if (m_CacheState.m_Manifest)
        {
            for (const auto& entry : m_CacheState.m_Manifest->m_Cgus)
            {
                recorded.emplace(entry.m_Key, &entry);
            }
        }
        // Every reused object is verified against its MAC'd record (with stat-index
        // fast path under 2s racily-clean guard); P2 b1: verified on the pool (-j)
        // in CGU order.
        std::vector<const ManifestEntry*> entries(k_CguCount, nullptr);
        for (size_t i = 0; i < k_CguCount; ++i)
        {
            const auto k_Found = recorded.find(m_Artifacts.m_Keys[i]);
            // P2 a4: a copying CGU reuses only under the key of its recorded callees.
            entries[i] =
                k_Found == recorded.end() || (k_Copying && !m_Artifacts.m_Callees[i]) ? nullptr : k_Found->second;
        }
        std::vector<char> present(k_CguCount, 0);
        // Each worker writes only its own slot. A global std lookup can follow a
        // local miss.
        std::vector<ObjectReads> reads(k_CguCount);
        RunPool(m_FileRequest.m_Jobs ? std::min(m_FileRequest.m_Jobs, k_CguCount) : DefaultWorkers(k_CguCount),
                k_CguCount,
                [&](size_t i)
                {
                    present[i] =
                        entries[i] && m_CacheState.k_Store.Get(m_Artifacts.m_Keys[i], entries[i]->m_Digest,
                                                               entries[i]->m_Size, &m_CacheState.m_StatIndex, &reads[i])
                            ? 1
                            : 0;
                    return true;
                });

        std::vector<std::optional<FileDigest>> stdHits(k_CguCount);
        CheckStandardObjects(present, reads, stdHits);
        ResolveObjects(recorded, present, reads, stdHits);
        const auto k_CguLabel = [&](size_t idx)
        {
            const auto& cgu = m_Cgus.m_Cgus[idx];
            std::string name = cgu.m_WholeProgram   ? std::string("<program>")
                               : cgu.m_StdInstances ? std::string("<std-instances>")
                               : cgu.m_Instances    ? std::string("<instances>")
                                                    : m_Program.m_Units[cgu.m_Unit]->m_Module.m_Name;
            if (cgu.m_Buckets > 1)
            {
                name += '#' + std::to_string(cgu.m_Bucket);
            }
            return name;
        };
        if (!m_Artifacts.m_Misses.empty() || !m_CacheState.m_Manifest)
        {
            if (m_FileRequest.m_ExplainCache)
            {
                for (size_t i = 0; i < k_CguCount; ++i)
                {
                    if (m_Artifacts.m_StdReused[i])
                    {
                        m_CguExplain += "[cache] cgu " + std::to_string(i) + " (" + k_CguLabel(i) +
                                        ") reused from global stdlib cache\n";
                    }
                }
                if (m_FileRequest.m_NoIncremental)
                {
                    m_CguExplain += "[cache] cgu cache bypassed (--no-incremental)\n";
                }
                else if (!m_CacheState.k_UseStore)
                {
                    m_CguExplain += "[cache] cgu cache disabled (emit-llvm or fault injection)\n";
                }
                else if (!m_CacheState.m_Manifest)
                {
                    m_CguExplain += "[cache] no cgu manifest (rebuilding " +
                                    std::to_string(m_Artifacts.m_Misses.size()) + " of " + std::to_string(k_CguCount) +
                                    " cgus)\n";
                }
                else
                {
                    for (const size_t k_I : m_Artifacts.m_Misses)
                    {
                        if (k_Copying && !m_Artifacts.m_Callees[k_I])
                        {
                            m_CguExplain += "[cache] cgu " + std::to_string(k_I) + " (" + k_CguLabel(k_I) +
                                            ") copy callees changed (no copy record)\n";
                        }
                        else if (recorded.find(m_Artifacts.m_Keys[k_I]) == recorded.end())
                        {
                            m_CguExplain += "[cache] cgu " + std::to_string(k_I) + " (" + k_CguLabel(k_I) +
                                            ") key miss" + (k_Copying ? " or copy callees changed\n" : "\n");
                        }
                        else
                        {
                            m_CguExplain += "[cache] cgu " + std::to_string(k_I) + " (" + k_CguLabel(k_I) +
                                            ") store object missing/corrupt\n";
                        }
                    }
                }
            }
            return false;
        }

        return true;
    }
    auto CheckProducts(bool requireNotices) -> bool
    {
        // Every object reused: the executable is current only if its record (link
        // identity, these keys in link order, its bytes) is the one the manifest
        // vouches for. A deleted PDB of a Windows debug build relinks (H1.3a), as
        // does a deleted import library of a Windows DLL (RF2.a2).
        const auto k_Record = ExecutableRecord(m_CacheState.k_Secret, m_BuildIdentity.m_LinkIdentity,
                                               m_Artifacts.m_Keys, m_FileRequest.m_Output);
        const bool k_ExeMatch =
            k_Record && m_CacheState.m_Manifest && DigestEqual(*k_Record, m_CacheState.m_Manifest->m_Executable);
        const bool k_LibMissing = LibraryProductsMissing(*m_FilePlan.m_Selected, m_FileRequest.m_LibraryKind, "",
                                                         m_FilePlan.m_DebugName, m_FileRequest.m_Output);
        const bool k_SanMissing =
            SanitizerRuntimeMissing(*m_FilePlan.m_Selected, m_FileRequest.m_Sanitize, m_FileRequest.m_Output);
        bool androidSidecarsMissing = false;
        if (std::string_view(m_FilePlan.m_Selected->m_Os) == "android")
        {
            const bool k_IsShared = m_FileRequest.m_LibraryKind == "shared";
            const bool k_HasStrip = m_FilePlan.m_AndroidProvider && !m_FilePlan.m_AndroidProvider->m_Strip.empty();
            const AndroidArtifactBundlePaths k_Bundle =
                ResolveAndroidBundlePaths(m_FileRequest.m_Output, k_IsShared, m_FileRequest.m_HeaderPath);
            androidSidecarsMissing = !MissingAndroidSidecars(k_Bundle, k_IsShared && k_HasStrip, k_IsShared,
                                                             !m_FileRequest.m_HeaderPath.empty(), true)
                                          .empty();
        }
        std::error_code noticesEc;
        const bool k_NoticesMissing =
            requireNotices && !Fs::is_regular_file(ThirdPartyNoticesPath(m_FileRequest.m_Output), noticesEc);
        bool devDepsMissing = false;
        if (m_FilePlan.m_DevSharedDepsActive)
        {
            if (auto ok = TryRequireNoLinks(m_Cache, Fs::path("dev-deps-sidecar"), "dev-deps sidecar"); !ok)
            {
                Source& rootSource = *m_Program.m_Units[0]->m_Source;
                RecordFailure(rootSource, Diagnostic{"E9000", ok.error(), {0, 0}, rootSource.Locate({0, 0})});
                return false;
            }
            devDepsMissing = true; // Fail closed unless MAC-verified sidecar & runtime match.
            if (QueryFileStat(m_CacheState.k_DevDepsSidecarFile))
            {
                const auto k_Sc = ReadBounded(m_CacheState.k_DevDepsSidecarFile, 8192);
                if (k_Sc.m_Status == BoundedRead::Status::Ok)
                {
                    if (const auto k_Parsed = ParseDevDepsSidecar(m_CacheState.k_Secret, k_Sc.m_Text))
                    {
                        if (!k_Parsed->m_HasRuntime)
                        {
                            devDepsMissing = false;
                        }
                        else
                        {
                            const auto k_CheckRt = [&](const std::string& filename, const FileDigest& expected,
                                                       Fs::path& pathOut, FileDigest& digOut) -> bool
                            {
                                const Fs::path k_RtFile = m_FileRequest.m_Output.parent_path() / filename;
                                std::error_code rtEc;
                                const auto k_St = Fs::symlink_status(k_RtFile, rtEc);
                                if (rtEc || !Fs::is_regular_file(k_St) || Fs::is_symlink(k_St))
                                {
                                    return false;
                                }
                                const auto k_RtDig =
                                    m_CacheState.m_StatIndex.ProductDigestOf(k_RtFile, k_DevDepsMaxBytes);
                                if (!k_RtDig || k_RtDig->m_Size != expected.m_Size ||
                                    !DigestEqual(k_RtDig->m_Digest, expected.m_Digest))
                                {
                                    return false;
                                }
                                pathOut = k_RtFile;
                                digOut = *k_RtDig;
                                return true;
                            };
                            Fs::path rt0Path;
                            FileDigest rt0Dig{};
                            bool allOk = k_CheckRt(k_Parsed->m_Filename, k_Parsed->m_Digest, rt0Path, rt0Dig);
                            std::vector<std::pair<Fs::path, FileDigest>> extraPlaced;
                            if (allOk)
                            {
                                extraPlaced.reserve(k_Parsed->m_ExtraEntries.size());
                                for (const auto& entry : k_Parsed->m_ExtraEntries)
                                {
                                    Fs::path ep;
                                    FileDigest ed{};
                                    if (!k_CheckRt(entry.m_Filename, entry.m_Digest, ep, ed))
                                    {
                                        allOk = false;
                                        break;
                                    }
                                    extraPlaced.emplace_back(std::move(ep), ed);
                                }
                            }
                            if (allOk)
                            {
                                m_CacheState.m_PlacedDevDepsRuntime = std::move(rt0Path);
                                m_CacheState.m_PlacedDevDepsDigest = rt0Dig;
                                m_CacheState.m_PlacedDevDepsExtra = std::move(extraPlaced);
                                devDepsMissing = false;
                            }
                        }
                    }
                }
            }
        }
        const bool k_FullHit = k_ExeMatch && !k_LibMissing && !k_SanMissing && !androidSidecarsMissing &&
                               !k_NoticesMissing && !devDepsMissing;
        if (m_FileRequest.m_ExplainCache)
        {
            if (k_FullHit)
            {
                m_CguExplain += "[cache] all " + std::to_string(k_CguCount) + " cgus reused\n";
            }
            else if (!k_ExeMatch)
            {
                m_CguExplain += "[cache] link identity or output binary changed (relinking)\n";
            }
            else if (k_LibMissing)
            {
                m_CguExplain += "[cache] library side product missing (relinking)\n";
            }
            else if (k_SanMissing)
            {
                m_CguExplain += "[cache] sanitizer runtime missing (relinking)\n";
            }
            else if (androidSidecarsMissing)
            {
                m_CguExplain += "[cache] Android sidecar (manifest/header/symbols/packaged) missing (relinking)\n";
            }
            else if (k_NoticesMissing)
            {
                m_CguExplain += "[cache] third-party notices missing (relinking)\n";
            }
            else if (devDepsMissing)
            {
                m_CguExplain += "[cache] dev-shared-deps runtime library missing (relinking)\n";
            }
        }
        return k_FullHit;
    }
    [[nodiscard]]
    auto CheckSummaries(const BodySummaries* summaries, const WarmRecheck& warm) const
        -> std::expected<void, SummaryStale>
    {
        // P2 b4 + I02: any skipped unit or function-reused body has no checked AST
        // to lower; every CGU containing one must hit the validated object store.
        for (const auto k_I : m_Artifacts.m_Misses)
        {
            const auto& cgu = m_Cgus.m_Cgus[k_I];
            for (const auto& cf : cgu.m_Fns)
            {
                if (cf.m_Function && (cf.m_Function->m_FnSummarySkipped || cf.m_Function->m_SummarySkipped))
                {
                    return std::unexpected(SummaryStale{});
                }
            }
        }
        if (summaries)
        {
            for (const auto k_I : m_Artifacts.m_Misses)
            {
                // P2 b7: an instance CGU lowers generic bodies, which are always
                // checked.
                const auto& cgu = m_Cgus.m_Cgus[k_I];
                if (cgu.m_WholeProgram || (!cgu.m_Instances && summaries->Skips(cgu.m_Unit)))
                {
                    return std::unexpected(SummaryStale{});
                }
            }
            m_Timings.m_Counters.m_UnitsSummarized = summaries->m_SkippedUnits;
            for (const auto& unit : m_Program.m_Units)
            {
                for (const auto& f : unit->m_Module.m_Functions)
                {
                    m_Timings.m_Counters.m_BodiesUnparsed += f.m_LazyBody.m_End != 0 ? 1 : 0;
                }
            }
        }
        else if (warm.m_Reused && warm.m_Cached)
        {
            for (const auto k_I : m_Artifacts.m_Misses)
            {
                const auto& cgu = m_Cgus.m_Cgus[k_I];
                if (cgu.m_WholeProgram ||
                    (!cgu.m_Instances && cgu.m_Unit < warm.m_Cached->m_UnitHadSkippedBodies.size() &&
                     warm.m_Cached->m_UnitHadSkippedBodies[cgu.m_Unit]))
                {
                    return std::unexpected(SummaryStale{});
                }
            }
        }
        if (m_FileRequest.m_ExplainCache)
        {
            const Progress::Hold k_Quiet;
            std::cerr << m_CguExplain << m_Timings.m_Counters.ExplainObjects();
        }
        return {};
    }
};
} // namespace

auto ValidateLinkedArtifact(const Fs::path& stagedOutput, const TargetDescription& target, std::string_view libraryKind,
                            bool isTestBuild, bool isCrossLink, std::string_view expectedSoname,
                            const std::vector<std::string>& forbiddenSubstrings) -> std::expected<void, std::string>
{
    const std::string_view k_TargetOs(target.m_Os);
    if (k_TargetOs != "linux" && k_TargetOs != "android")
    {
        return {};
    }
    const bool k_IsAndroid = k_TargetOs == "android";
    if (k_IsAndroid && libraryKind != "static" && libraryKind != "shared")
    {
        return std::unexpected("Android native builds support static archives and shared libraries only (reason: "
                               "android_operation_unsupported)");
    }
    const std::uint16_t k_ExpectedMachine = ElfMachineForArch(target.m_Arch);
    if (k_ExpectedMachine == 0)
    {
        return std::unexpected("unsupported ELF target architecture '" + std::string(target.m_Arch) + "'");
    }
    auto bytesRes = TryReadWholeFile(stagedOutput);
    if (!bytesRes)
    {
        return std::unexpected("cannot inspect staged artifact '" + stagedOutput.string() + "': " + bytesRes.error());
    }
    if (libraryKind == "static")
    {
        auto memberRes = ValidateArchiveMachine(*bytesRes, k_ExpectedMachine, stagedOutput.string(), true);
        if (!memberRes)
        {
            return std::unexpected(memberRes.error());
        }
        return {};
    }
    ElfValidationExpectations expected;
    if (libraryKind == "shared" || libraryKind == "reloadable")
    {
        expected.m_ProductKind = std::string(libraryKind);
        expected.m_ExpectedSoname = std::string(expectedSoname);
    }
    else if (isTestBuild)
    {
        expected.m_ProductKind = "test";
        expected.m_ExpectedInterpreter = DefaultDynamicInterpreter(target.m_Arch);
        expected.m_RequirePie = isCrossLink;
    }
    else
    {
        expected.m_ProductKind = "executable";
        expected.m_ExpectedInterpreter = DefaultDynamicInterpreter(target.m_Arch);
        expected.m_RequirePie = isCrossLink;
    }
    expected.m_ExpectedMachine = k_ExpectedMachine;
    expected.m_RequireBuildId = isCrossLink;
    expected.m_ForbidAbsoluteRunpath = isCrossLink;
    expected.m_ForbiddenSubstrings = forbiddenSubstrings;
    auto infoRes = ValidateElfArtifact(*bytesRes, expected);
    if (!infoRes)
    {
        return std::unexpected("linked artifact validation failed for '" + stagedOutput.string() +
                               "': " + infoRes.error());
    }
    return {};
}

auto ArtifactValidation::Run(const CHeader& libraryHeader, UnitInputs& unitInput, bool requireNotices,
                             const BodySummaries* summaries, const WarmRecheck& warm, bool isRetry) const
    -> std::expected<bool, SummaryStale>
{
    ValidationPass pass(*this);
    const bool k_Hit = m_Timings.Measure("artifact_validation",
                                         [&]
                                         {
                                             pass.ReadKeys(libraryHeader, unitInput, isRetry);
                                             if (!m_Program.m_Units.empty() && m_Program.m_Units[0]->m_Source &&
                                                 !m_Program.m_Units[0]->m_Source->m_Diagnostics.empty())
                                             {
                                                 return false;
                                             }
                                             return pass.CheckObjects() && pass.CheckProducts(requireNotices);
                                         });
    if (const auto k_Checked = pass.CheckSummaries(summaries, warm); !k_Checked)
    {
        return std::unexpected(k_Checked.error());
    }
    if (pass.m_PendingDelta && !pass.m_PendingDeltaFile.empty())
    {
        (void)WriteCguKeyDelta(m_CacheState.k_Secret, pass.m_PendingDeltaFile, *pass.m_PendingDelta);
    }
    return k_Hit;
}
} // namespace Agni
