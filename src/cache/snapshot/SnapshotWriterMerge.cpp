#include "cache/snapshot/SnapshotWriterInternal.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

#include "base/Digest.hpp"
#include "base/FileMetadata.hpp"
#include "cache/snapshot/Binary.hpp"
#include "cache/snapshot/Format.hpp"
#include "cache/snapshot/Manifest.hpp"
#include "cache/snapshot/ProgramTables.hpp"
#include "cache/snapshot/SnapshotStore.hpp"
#include "cache/snapshot/SourceStamp.hpp"
#include "model/Program.hpp"
#include "source/ExportRoute.hpp"

namespace Agni::SnapshotInternal
{

namespace Fs = std::filesystem;

void MergeExistingSnapshot(const Digest& contextDigest, const Fs::path& rootDir, const StdSnapshot* existingToMerge,
                           int64_t nowNs, std::map<std::string, SnapshotUnitRecord>& mergedUnits, ProgramTablesBlob& pt)
{
    if (!existingToMerge || !DigestEqual(existingToMerge->m_ContextDigest, contextDigest))
    {
        return;
    }
    for (const auto& eu : existingToMerge->m_Units)
    {
        if (mergedUnits.contains(eu.m_ModuleName))
        {
            continue;
        }
        if (mergedUnits.size() >= k_StdSnapshotMaxUnits)
        {
            break;
        }
        FileStatMeta dummy{};
        const Fs::path k_Full = rootDir / Fs::path(eu.m_RelPath);
        if (!VerifyStdSnapshotUnitFresh(eu, k_Full, nowNs, dummy))
        {
            continue;
        }
        const std::string_view k_ExistingRaw = existingToMerge->RawView();
        if (static_cast<size_t>(eu.m_SourceOffset) + eu.m_SourceSize > k_ExistingRaw.size() ||
            static_cast<size_t>(eu.m_BlobOffset) + eu.m_BlobSize > k_ExistingRaw.size())
        {
            continue;
        }
        SnapshotUnitRecord rec;
        rec.m_Index = eu;
        rec.m_SourceBytes.assign(k_ExistingRaw.data() + eu.m_SourceOffset, eu.m_SourceSize);
        rec.m_BlobBytes.assign(k_ExistingRaw.data() + eu.m_BlobOffset, eu.m_BlobSize);
        mergedUnits.emplace(eu.m_ModuleName, std::move(rec));
    }

    // Keep only existing-only units whose transitive `dep_modules` are all in
    // `merged_units`.
    bool pruned = true;
    while (pruned)
    {
        pruned = false;
        for (auto it = mergedUnits.begin(); it != mergedUnits.end();)
        {
            bool depsOk = true;
            for (const auto& d : it->second.m_Index.m_DepModules)
            {
                if (!mergedUnits.contains(d))
                {
                    depsOk = false;
                    break;
                }
            }
            if (!depsOk)
            {
                it = mergedUnits.erase(it);
                pruned = true;
            }
            else
            {
                ++it;
            }
        }
    }

    const std::string_view k_ExistingRaw = existingToMerge->RawView();
    if (static_cast<size_t>(existingToMerge->m_ProgOffset) + existingToMerge->m_ProgSize > k_ExistingRaw.size())
    {
        return;
    }
    ProgramTablesBlob eptStorage;
    const ProgramTablesBlob* eptPtr = nullptr;
    if (existingToMerge->m_RawBytes.empty() && existingToMerge->m_DecodedProgTables)
    {
        eptPtr = static_cast<const ProgramTablesBlob*>(existingToMerge->m_DecodedProgTables.get());
    }
    else
    {
        const std::string_view k_Ebytes(k_ExistingRaw.data() + existingToMerge->m_ProgOffset,
                                        existingToMerge->m_ProgSize);
        if (DecodeProgramTables(k_Ebytes, eptStorage))
        {
            eptPtr = &eptStorage;
        }
    }
    if (!eptPtr)
    {
        return;
    }
    const ProgramTablesBlob& ept = *eptPtr;
    std::unordered_set<std::string> validMods;
    validMods.reserve(mergedUnits.size());
    for (const auto& [k_M, k_Unused] : mergedUnits)
    {
        validMods.insert(k_M);
    }
    pt.m_HasConstFor = pt.m_HasConstFor || ept.m_HasConstFor;
    pt.m_AliasResultPositions = std::max(pt.m_AliasResultPositions, ept.m_AliasResultPositions);
    pt.m_TypeNameBytesSpent = std::max(pt.m_TypeNameBytesSpent, ept.m_TypeNameBytesSpent);
    MergeRawEntries(pt.m_StructInstances, ept.m_StructInstances, validMods);
    MergeRawEntries(pt.m_EnumInstances, ept.m_EnumInstances, validMods);
    MergeRawEntries(pt.m_TupleStructures, ept.m_TupleStructures, validMods);
    MergeRawEntries(pt.m_ClosureEnvironments, ept.m_ClosureEnvironments, validMods);
    MergeRawEntries(pt.m_ResultShapes, ept.m_ResultShapes, validMods);
    for (const auto& [k_K, k_Lay] : ept.m_NominalLayouts)
    {
        pt.m_NominalLayouts.try_emplace(k_K, k_Lay);
    }
    for (const auto& [k_K, k_D] : ept.m_NominalDepths)
    {
        pt.m_NominalDepths.try_emplace(k_K, k_D);
    }
    MergeRawEntries(pt.m_Conformances, ept.m_Conformances, validMods);
    MergeRawEntries(pt.m_AssociatedTypes, ept.m_AssociatedTypes, validMods);
    MergeRawEntries(pt.m_AssociatedConsts, ept.m_AssociatedConsts, validMods);
    MergeRawEntries(pt.m_ConformanceMethods, ept.m_ConformanceMethods, validMods);
    MergeRawEntries(pt.m_ConformanceHomes, ept.m_ConformanceHomes, validMods);
    MergeRawEntries(pt.m_StructInterfaceMethods, ept.m_StructInterfaceMethods, validMods);
    MergeRawEntries(pt.m_ConstForReqs, ept.m_ConstForReqs, validMods);
    MergeRawEntries(pt.m_GenericEdges, ept.m_GenericEdges, validMods);
    MergeRawEntries(pt.m_StaticAssertReqs, ept.m_StaticAssertReqs, validMods);
}

auto AssembleSnapshotBytes(const Digest& secret, const Digest& contextDigest, const Program& program,
                           const StdSnapshot* existingToMerge, std::map<std::string, SnapshotUnitRecord>& mergedUnits,
                           const ProgramTablesBlob& pt, bool tracePkg) -> std::optional<std::string>
{
    const auto k_FailSnap = [&](const char* why) -> std::optional<std::string>
    {
        if (tracePkg)
        {
            std::fprintf(stderr, "[pkg-snap] fail_snap: %s\n", why);
        }
        return std::nullopt;
    };

    // Assemble final binary file:
    //   [48B header (magic + version + flags + MAC)]
    //   [context_digest (32B) + manifest_digest (32B) + prog_offset (4B) +
    //   prog_size (4B)] [unit_index_table] [program_tables_blob] [unit
    //   source_bytes & blob_bytes ...]
    const std::string k_ProgBlob = EncodeProgramTables(pt);
    std::vector<SnapshotUnitRecord*> ordered;
    ordered.reserve(mergedUnits.size());
    std::vector<StdSnapshotUnitIndex> manifestUnits;
    manifestUnits.reserve(mergedUnits.size());
    for (auto& [k_Unused, rec] : mergedUnits)
    {
        ordered.push_back(&rec);
        manifestUnits.push_back(rec.m_Index);
    }
    std::map<std::pair<std::string, std::string>, ModuleExportRoute> mergedRoutes;
    if (program.m_SnapshotHydration)
    {
        for (const auto& route : program.m_SnapshotHydration->m_ExportRoutes)
        {
            if (mergedUnits.contains(route.m_TargetModule) && !route.m_Hops.empty() &&
                route.m_Hops.size() <= k_StdSnapshotMaxExportHops)
            {
                mergedRoutes.insert_or_assign({route.m_FromModule, route.m_SymbolName}, route);
            }
        }
    }
    if (existingToMerge)
    {
        for (const auto& route : existingToMerge->m_ExportRoutes)
        {
            if (mergedUnits.contains(route.m_TargetModule) && !route.m_Hops.empty() &&
                route.m_Hops.size() <= k_StdSnapshotMaxExportHops)
            {
                mergedRoutes.try_emplace({route.m_FromModule, route.m_SymbolName}, route);
            }
        }
    }
    std::vector<ModuleExportRoute> orderedRoutes;
    orderedRoutes.reserve(std::min(mergedRoutes.size(), k_StdSnapshotMaxExportRoutes));
    for (auto& [k_Unused, route] : mergedRoutes)
    {
        if (orderedRoutes.size() >= k_StdSnapshotMaxExportRoutes)
        {
            break;
        }
        orderedRoutes.push_back(std::move(route));
    }

    const Digest k_ManifestDigest = ComputeManifestDigest(manifestUnits, orderedRoutes);

    // Compute exact index table size first using fixed-width u32 offsets so
    // offsets are known!
    const auto k_BuildIndexBody = [&](uint32_t progOff, const std::vector<std::pair<uint32_t, uint32_t>>& srcOffs,
                                      const std::vector<std::pair<uint32_t, uint32_t>>& blobOffs)
    {
        BinWriter w;
        w.Bytes(contextDigest.data(), k_HashSize);
        w.Bytes(k_ManifestDigest.data(), k_HashSize);
        w.WriteU32(progOff);
        w.WriteU32(static_cast<uint32_t>(k_ProgBlob.size()));
        w.WriteVarUint(ordered.size());
        for (size_t i = 0; i < ordered.size(); ++i)
        {
            const auto& idx = ordered[i]->m_Index;
            w.WriteRawString(idx.m_ModuleName);
            WriteSourceStamp(w, idx);
            w.WriteVarUint(idx.m_DepModules.size());
            for (const auto& d : idx.m_DepModules)
            {
                w.WriteRawString(d);
            }
            w.WriteU32(srcOffs[i].first);
            w.WriteU32(srcOffs[i].second);
            w.WriteU32(blobOffs[i].first);
            w.WriteU32(blobOffs[i].second);
        }
        w.WriteVarUint(orderedRoutes.size());
        for (const auto& route : orderedRoutes)
        {
            w.WriteRawString(route.m_FromModule);
            w.WriteRawString(route.m_SymbolName);
            w.WriteRawString(route.m_TargetModule);
            w.WriteRawString(route.m_TargetSymbol);
            w.WriteVarUint(route.m_Hops.size());
            for (const auto& hop : route.m_Hops)
            {
                w.WriteRawString(hop.m_ModuleName);
                WriteSourceStamp(w, hop);
                w.WriteU32(hop.m_SourceSize);
            }
        }
        return std::move(w.m_Buf);
    };

    std::vector<std::pair<uint32_t, uint32_t>> srcOffs(ordered.size(), {0, 0});
    std::vector<std::pair<uint32_t, uint32_t>> blobOffs(ordered.size(), {0, 0});
    const std::string k_DryIndex = k_BuildIndexBody(0, srcOffs, blobOffs);

    uint64_t cursor = k_StdSnapshotHeaderBytes + k_DryIndex.size();
    if (cursor + k_ProgBlob.size() > k_StdSnapshotMaxBytes)
    {
        return k_FailSnap("prog_blob_too_big");
    }
    const auto k_ProgOff = static_cast<uint32_t>(cursor);
    cursor += k_ProgBlob.size();
    for (size_t i = 0; i < ordered.size(); ++i)
    {
        const auto k_Ssz = ordered[i]->m_SourceBytes.size();
        const auto k_Bsz = ordered[i]->m_BlobBytes.size();
        if (cursor + k_Ssz + k_Bsz > k_StdSnapshotMaxBytes)
        {
            return k_FailSnap("unit_blob_too_big");
        }
        srcOffs[i] = {static_cast<uint32_t>(cursor), static_cast<uint32_t>(k_Ssz)};
        cursor += k_Ssz;
        blobOffs[i] = {static_cast<uint32_t>(cursor), static_cast<uint32_t>(k_Bsz)};
        cursor += k_Bsz;
    }
    const std::string k_FinalIndex = k_BuildIndexBody(k_ProgOff, srcOffs, blobOffs);
    if (k_FinalIndex.size() != k_DryIndex.size())
    {
        return k_FailSnap("index_size_drift");
    }

    std::string out;
    out.reserve(static_cast<size_t>(cursor));
    out.append(k_StdSnapshotMagic, sizeof(k_StdSnapshotMagic));
    AppendU32Le(out, k_StdSnapshotVersion);
    AppendU32Le(out, 0u);
    out.append(k_HashSize, '\0'); // MAC placeholder at bytes 16..47
    out.append(k_FinalIndex);
    out.append(k_ProgBlob);
    for (const auto* rec : ordered)
    {
        out.append(rec->m_SourceBytes);
        out.append(rec->m_BlobBytes);
    }
    if (out.size() > k_StdSnapshotMaxBytes)
    {
        return std::nullopt;
    }

    const Digest k_Mac = ComputeSnapshotMac(
        secret, std::string_view(out.data(), 16),
        std::string_view(out.data() + k_StdSnapshotHeaderBytes, out.size() - k_StdSnapshotHeaderBytes));
    std::memcpy(out.data() + 16, k_Mac.data(), k_HashSize);
    return out;
}

} // namespace Agni::SnapshotInternal
