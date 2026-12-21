#include "cache/snapshot/SnapshotStore.hpp"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include "base/Digest.hpp"
#include "base/FileMetadata.hpp"
#include "base/Hash.hpp"
#include "base/StringHash.hpp"
#include "cache/snapshot/Binary.hpp"
#include "cache/snapshot/Format.hpp"
#include "cache/snapshot/Manifest.hpp"
#include "cache/snapshot/ModelReader.hpp"
#include "cache/snapshot/ProgramTables.hpp"
#include "cache/snapshot/References.hpp"
#include "cache/snapshot/SourceStamp.hpp"
#include "cache/StatIndex.hpp"
#include "daemon.hpp"
#include "daemon/SnapshotCache.hpp"
#include "language/Capabilities.hpp"
#include "model/Arena.hpp"
#include "model/Module.hpp"
#include "platform/Environment.hpp"
#include "platform/FileStat.hpp"
#include "platform/Files.hpp"
#include "source/ExportRoute.hpp"
#include "source/SourceFile.hpp"
#include "source/SourceLimits.hpp"
#include "source/Span.hpp"

namespace Agni
{
// Every route the loader can discover must fit the persisted format.
static_assert(k_ModuleExportHopLimit == k_StdSnapshotMaxExportHops);

namespace Fs = std::filesystem;

using SnapshotInternal::AstReader;
using SnapshotInternal::BinReader;
using SnapshotInternal::ComputeManifestDigest;
using SnapshotInternal::ComputeSnapshotMac;
using SnapshotInternal::DecodeProgramTables;
using SnapshotInternal::ProgramTablesBlob;
using SnapshotInternal::ReadSourceStamp;
using SnapshotInternal::ReadU32LeRaw;
using SnapshotInternal::ValidExportToken;

namespace
{

constexpr std::string_view k_SnapshotCtxDomain = "crux-std-cxmod-ctx-1\n";
auto AsciiIequals(std::string_view a, std::string_view b) -> bool
{
    if (a.size() != b.size())
    {
        return false;
    }
    for (size_t i = 0; i < a.size(); ++i)
    {
        const auto k_Ca = static_cast<unsigned char>(a[i]);
        const auto k_Cb = static_cast<unsigned char>(b[i]);
        const auto k_La = (k_Ca >= 'A' && k_Ca <= 'Z') ? static_cast<unsigned char>(k_Ca - 'A' + 'a') : k_Ca;
        const auto k_Lb = (k_Cb >= 'A' && k_Cb <= 'Z') ? static_cast<unsigned char>(k_Cb - 'A' + 'a') : k_Cb;
        if (k_La != k_Lb)
        {
            return false;
        }
    }
    return true;
}

auto MakeExportKey(std::string_view fromModule, std::string_view symbolName) -> std::string
{
    std::string key;
    key.reserve(fromModule.size() + 1 + symbolName.size());
    key.append(fromModule);
    key.push_back('\x1f');
    key.append(symbolName);
    return key;
}

} // namespace

auto StdSnapshotEnabled() -> bool
{
    if (const auto k_Val = TryAgniEnv("STD_SNAPSHOT"); k_Val && *k_Val)
    {
        if (AsciiIequals(**k_Val, "off") || **k_Val == "0" || AsciiIequals(**k_Val, "false"))
        {
            return false;
        }
    }
    return true;
}

auto StdSnapshotNowNs() -> int64_t
{
    const auto k_Now = std::chrono::system_clock::now().time_since_epoch();
    return std::chrono::duration_cast<std::chrono::nanoseconds>(k_Now).count();
}

namespace
{
auto SnapshotStatIsClean(const FileStatMeta& st, int64_t nowNs) -> bool
{
    if (st.m_FileIdLo == 0 && st.m_FileIdHi == 0)
    {
        return false;
    }
    const int64_t k_NewestNs = std::max(st.m_MtimeNs, st.m_CtimeNs);
    if (st.m_MtimeNs <= 0 || k_NewestNs <= 0 || k_NewestNs > nowNs)
    {
        return false;
    }
    return (nowNs - k_NewestNs) >= k_StatIndexRacilyCleanNs;
}
} // namespace

auto StdSnapshotContextDigest(std::string_view stdSummaryContext, const Fs::path& stdRoot) -> Digest
{
    Hasher h;
    h.Update(k_SnapshotCtxDomain);
    h.Update(std::to_string(k_StdSnapshotVersion)).Update("\n");
    h.Update(std::to_string(stdSummaryContext.size())).Update(":").Update(stdSummaryContext).Update("\n");
    const std::string k_RootStr = stdRoot.generic_string();
    h.Update(std::to_string(k_RootStr.size())).Update(":").Update(k_RootStr).Update("\n");
    if (k_StrictCapabilityPromises)
    {
        h.Update("strict_cap_promises=1\n");
    }
    return h.GetDigest();
}

auto StdSnapshot::DecodeUnit(size_t snapIdx, const Fs::path& canonicalPath, Source& outSource, Module& outModule,
                             std::vector<Span>& outInactiveSpans, StdSnapshotUnitFixups& outFixups) const -> bool
{
    if (snapIdx >= m_Units.size())
    {
        return false;
    }
    const auto& u = m_Units[snapIdx];
    const std::string_view k_Raw = RawView();
    if (static_cast<size_t>(u.m_SourceOffset) + u.m_SourceSize > k_Raw.size() ||
        static_cast<size_t>(u.m_BlobOffset) + u.m_BlobSize > k_Raw.size())
    {
        return false;
    }
    outSource.m_Path = canonicalPath.string();
    outSource.m_Text.assign(k_Raw.data() + u.m_SourceOffset, u.m_SourceSize);
    outSource.IndexLines();

    BinReader reader(k_Raw.data() + u.m_BlobOffset, u.m_BlobSize);
    if (!reader.ReadStringTable())
    {
        return false;
    }
    outFixups = {};
    outInactiveSpans.clear();
    outModule = Module{};
    const auto k_Arena = EnsureArena(outModule);
    {
        const AstArenaScope k_Scope(k_Arena.get());
        AstReader ar{reader, &outFixups, nullptr, nullptr};
        ar.ReadUnitBlob(outModule, outInactiveSpans);
    }
    if (reader.m_Failed || reader.Remaining() != 0)
    {
        return false;
    }
    // Rebuild constant_index and alias_index for O(1) lookup by user units.
    outModule.m_ConstantIndex = std::make_unique<StringUnorderedMap<size_t>>();
    outModule.m_AliasIndex = std::make_unique<StringUnorderedMap<size_t>>();
    outModule.m_ConstantIndex->reserve(outModule.m_Constants.size());
    outModule.m_AliasIndex->reserve(outModule.m_Aliases.size());
    for (size_t i = 0; i < outModule.m_Constants.size(); ++i)
    {
        (*outModule.m_ConstantIndex)[outModule.m_Constants[i].m_Name] = i;
    }
    for (size_t i = 0; i < outModule.m_Aliases.size(); ++i)
    {
        (*outModule.m_AliasIndex)[outModule.m_Aliases[i].m_Name] = i;
    }
    return true;
}

auto ParseStdSnapshot(const Digest& secret, const Digest& expectedContextDigest, std::string bytes, size_t maxBytes)
    -> std::optional<StdSnapshot>
{
    if (bytes.size() < k_StdSnapshotHeaderBytes || bytes.size() > maxBytes)
    {
        return std::nullopt;
    }
    if (std::memcmp(bytes.data(), k_StdSnapshotMagic, sizeof(k_StdSnapshotMagic)) != 0)
    {
        return std::nullopt;
    }
    const uint32_t k_Version = ReadU32LeRaw(bytes.data() + 8);
    const uint32_t k_Flags = ReadU32LeRaw(bytes.data() + 12);
    if (k_Version != k_StdSnapshotVersion || k_Flags != 0)
    {
        return std::nullopt;
    }
    Digest recordedMac{};
    std::memcpy(recordedMac.data(), bytes.data() + 16, k_HashSize);
    const std::string_view k_Header16(bytes.data(), 16);
    const std::string_view k_Payload(bytes.data() + k_StdSnapshotHeaderBytes, bytes.size() - k_StdSnapshotHeaderBytes);
    // Authenticate entire header + payload in constant time BEFORE parsing any
    // payload byte!
    const Digest k_ComputedMac = ComputeSnapshotMac(secret, k_Header16, k_Payload);
    if (!DigestEqual(recordedMac, k_ComputedMac))
    {
        return std::nullopt;
    }

    if (daemon_is_server_process())
    {
        if (auto cached = DaemonLookupStdSnapshot(secret, expectedContextDigest, k_ComputedMac, bytes.size()))
        {
            return cached;
        }
    }

    BinReader r(k_Payload.data(), k_Payload.size());
    StdSnapshot snap;
    if (!r.ReadBytes(snap.m_ContextDigest.data(), k_HashSize) || !r.ReadBytes(snap.m_ManifestDigest.data(), k_HashSize))
    {
        return std::nullopt;
    }
    if (!DigestEqual(snap.m_ContextDigest, expectedContextDigest))
    {
        return std::nullopt;
    }
    snap.m_ProgOffset = r.ReadU32();
    snap.m_ProgSize = r.ReadU32();
    const size_t k_UnitCount = r.Count(k_StdSnapshotMaxUnits, 32);
    if (r.m_Failed || static_cast<uint64_t>(snap.m_ProgOffset) + snap.m_ProgSize > bytes.size() ||
        snap.m_ProgOffset < k_StdSnapshotHeaderBytes)
    {
        return std::nullopt;
    }
    snap.m_Units.resize(k_UnitCount);
    snap.m_ByRelPath.reserve(k_UnitCount);
    snap.m_ByModuleName.reserve(k_UnitCount);
    for (size_t i = 0; i < k_UnitCount; ++i)
    {
        auto& u = snap.m_Units[i];
        u.m_ModuleName = r.ReadRawString();
        if (!ReadSourceStamp(r, u))
        {
            return std::nullopt;
        }
        const size_t k_DepN = r.Count(k_StdSnapshotMaxUnits, 1);
        if (r.m_Failed)
        {
            return std::nullopt;
        }
        u.m_DepModules.resize(k_DepN);
        for (size_t j = 0; j < k_DepN; ++j)
        {
            u.m_DepModules[j] = r.ReadRawString();
        }
        u.m_SourceOffset = r.ReadU32();
        u.m_SourceSize = r.ReadU32();
        u.m_BlobOffset = r.ReadU32();
        u.m_BlobSize = r.ReadU32();
        if (r.m_Failed || u.m_ModuleName.empty() || u.m_SourceOffset < k_StdSnapshotHeaderBytes ||
            u.m_BlobOffset < k_StdSnapshotHeaderBytes ||
            static_cast<uint64_t>(u.m_SourceOffset) + u.m_SourceSize > bytes.size() ||
            static_cast<uint64_t>(u.m_BlobOffset) + u.m_BlobSize > bytes.size())
        {
            return std::nullopt;
        }
        if (i > 0 && !(snap.m_Units[i - 1].m_ModuleName < u.m_ModuleName))
        {
            return std::nullopt;
        }
        if (!snap.m_ByRelPath.emplace(u.m_RelPath, i).second || !snap.m_ByModuleName.emplace(u.m_ModuleName, i).second)
        {
            return std::nullopt;
        }
    }
    const size_t k_RouteCount = r.Count(k_StdSnapshotMaxExportRoutes, 16);
    if (r.m_Failed)
    {
        return std::nullopt;
    }
    snap.m_ExportRoutes.resize(k_RouteCount);
    snap.m_ByExportKey.reserve(k_RouteCount);
    for (size_t i = 0; i < k_RouteCount; ++i)
    {
        auto& route = snap.m_ExportRoutes[i];
        route.m_FromModule = r.ReadRawString();
        route.m_SymbolName = r.ReadRawString();
        route.m_TargetModule = r.ReadRawString();
        route.m_TargetSymbol = r.ReadRawString();
        if (r.m_Failed || !ValidExportToken(route.m_FromModule) || !ValidExportToken(route.m_SymbolName) ||
            !ValidExportToken(route.m_TargetModule) || !ValidExportToken(route.m_TargetSymbol) ||
            !snap.m_ByModuleName.contains(route.m_TargetModule))
        {
            return std::nullopt;
        }
        const size_t k_HopN = r.Count(k_StdSnapshotMaxExportHops, 48);
        if (r.m_Failed || k_HopN == 0)
        {
            return std::nullopt;
        }
        route.m_Hops.resize(k_HopN);
        for (size_t j = 0; j < k_HopN; ++j)
        {
            auto& hop = route.m_Hops[j];
            hop.m_ModuleName = r.ReadRawString();
            if (!ReadSourceStamp(r, hop))
            {
                return std::nullopt;
            }
            hop.m_SourceSize = r.ReadU32();
            if (r.m_Failed || !ValidExportToken(hop.m_ModuleName))
            {
                return std::nullopt;
            }
        }
        if (i > 0)
        {
            const auto& prev = snap.m_ExportRoutes[i - 1];
            if (std::tie(prev.m_FromModule, prev.m_SymbolName) >= std::tie(route.m_FromModule, route.m_SymbolName))
            {
                return std::nullopt;
            }
        }
        if (!snap.m_ByExportKey.emplace(MakeExportKey(route.m_FromModule, route.m_SymbolName), i).second)
        {
            return std::nullopt;
        }
    }
    if (r.m_Failed)
    {
        return std::nullopt;
    }
    if (!DigestEqual(snap.m_ManifestDigest, ComputeManifestDigest(snap.m_Units, snap.m_ExportRoutes)))
    {
        return std::nullopt;
    }
    if (daemon_is_server_process())
    {
        auto ptBlob = std::make_shared<ProgramTablesBlob>();
        const std::string_view k_ProgBytes(bytes.data() + snap.m_ProgOffset, snap.m_ProgSize);
        if (DecodeProgramTables(k_ProgBytes, *ptBlob))
        {
            snap.m_DecodedProgTables = std::move(ptBlob);
        }
        const size_t k_RawSize = bytes.size();
        snap.m_SharedRawBytes = std::make_shared<const std::string>(std::move(bytes));
        DaemonStoreStdSnapshot(secret, expectedContextDigest, k_ComputedMac, k_RawSize, snap);
    }
    else
    {
        snap.m_RawBytes = std::move(bytes);
    }
    return snap;
}

auto VerifyStdSnapshotFileFresh(const Digest& expectedBlake3, const FileStatMeta& expectedStat, uint32_t expectedSize,
                                int64_t storedAtNs, const Fs::path& fullPath, int64_t nowNs, FileStatMeta& outStat)
    -> bool
{
    const auto k_St = QueryFileStat(fullPath);
    if (!k_St)
    {
        return false;
    }
    outStat = *k_St;
    if (*k_St == expectedStat && SnapshotStatIsClean(*k_St, nowNs) && storedAtNs > 0 &&
        (storedAtNs - std::max(k_St->m_MtimeNs, k_St->m_CtimeNs)) >= k_StatIndexRacilyCleanNs)
    {
        return true;
    }
    // Inside the 2s racily-clean window or mtime/ctime drifted: verify exact file
    // bytes via BLAKE3.
    if (k_St->m_Size != expectedSize)
    {
        return false;
    }
    const auto k_Read = ReadBounded(fullPath, SourceSizeLimit());
    if (k_Read.m_Status != BoundedRead::Status::Ok || k_Read.m_Text.size() != expectedSize)
    {
        return false;
    }
    Hasher h;
    h.Update(k_Read.m_Text);
    return DigestEqual(h.GetDigest(), expectedBlake3);
}

auto VerifyStdSnapshotUnitFresh(const StdSnapshotUnitIndex& entry, const Fs::path& fullPath, int64_t nowNs,
                                FileStatMeta& outStat) -> bool
{
    return VerifyStdSnapshotFileFresh(entry.m_SourceBlake3, entry.m_Stat, entry.m_SourceSize, entry.m_StoredAtNs,
                                      fullPath, nowNs, outStat);
}

} // namespace Agni
