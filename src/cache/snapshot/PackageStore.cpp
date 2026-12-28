#include "cache/snapshot/PackageStore.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <limits>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "base/Digest.hpp"
#include "base/FileMetadata.hpp"
#include "base/Hash.hpp"
#include "cache/Files.hpp"
#include "cache/snapshot/Binary.hpp"
#include "cache/snapshot/Format.hpp"
#include "cache/snapshot/Manifest.hpp"
#include "cache/snapshot/PointerLookup.hpp"
#include "cache/snapshot/SnapshotStore.hpp"
#include "cache/snapshot/SnapshotWriter.hpp"
#include "cache/snapshot/SourceStamp.hpp"
#include "cache/SurfaceDependencies.hpp"
#include "Daemon.hpp"
#include "daemon/SnapshotCache.hpp"
#include "language/Capabilities.hpp"
#include "model/Program.hpp"
#include "model/SurfaceHash.hpp"
#include "model/Unit.hpp"
#include "platform/Environment.hpp"
#include "platform/FileStat.hpp"
#include "source/ShippedStd.hpp"
#include "source/SourceFile.hpp"

namespace Agni
{

namespace Fs = std::filesystem;

using SnapshotInternal::AppendU32Le;
using SnapshotInternal::BinReader;
using SnapshotInternal::BinWriter;
using SnapshotInternal::ComputeSnapshotMac;
using SnapshotInternal::PtrLookup;
using SnapshotInternal::ReadSourceStamp;
using SnapshotInternal::ReadU32LeRaw;
using SnapshotInternal::SerializeSnapshotImpl;
using SnapshotInternal::ValidExportRelPath;
using SnapshotInternal::WriteSourceStamp;

namespace
{

constexpr std::string_view k_PkgSnapshotMacDomain = "agni-pkg-agnipkgmod-mac-1\n";
constexpr std::string_view k_PkgSnapshotCtxDomain = "agni-pkg-agnipkgmod-ctx-1\n";

auto ClassifyUnreadableSnapshotFile(const Fs::path& file, size_t maxBytes) -> PackageSnapshotReadStatus
{
    if (file.empty())
    {
        return PackageSnapshotReadStatus::Absent;
    }
    std::error_code ec;
    const bool k_Exists = Fs::exists(file, ec);
    if (!ec && !k_Exists)
    {
        return PackageSnapshotReadStatus::Absent;
    }
    if (const auto k_Stat = QueryFileStat(file); k_Stat && k_Stat->m_Size > maxBytes)
    {
        return PackageSnapshotReadStatus::DeserializationError;
    }
    return PackageSnapshotReadStatus::IoError;
}

auto InnerStdBundleHasContextMismatch(const Digest& secret, const Digest& expectedContextDigest,
                                      std::string_view bundleBytes) -> bool
{
    if (bundleBytes.size() < k_StdSnapshotHeaderBytes + k_HashSize ||
        std::memcmp(bundleBytes.data(), k_StdSnapshotMagic, sizeof(k_StdSnapshotMagic)) != 0)
    {
        return false;
    }
    const uint32_t k_Version = ReadU32LeRaw(bundleBytes.data() + 8);
    const uint32_t k_Flags = ReadU32LeRaw(bundleBytes.data() + 12);
    if (k_Version != k_StdSnapshotVersion || k_Flags != 0u)
    {
        return false;
    }
    Digest recordedMac{};
    std::memcpy(recordedMac.data(), bundleBytes.data() + 16, k_HashSize);
    const std::string_view k_Header16 = bundleBytes.substr(0, 16);
    const std::string_view k_Payload = bundleBytes.substr(k_StdSnapshotHeaderBytes);
    if (!DigestEqual(recordedMac, ComputeSnapshotMac(secret, k_Header16, k_Payload)))
    {
        return false;
    }
    Digest innerCtx{};
    std::memcpy(innerCtx.data(), k_Payload.data(), k_HashSize);
    return !DigestEqual(innerCtx, expectedContextDigest);
}

} // namespace

auto PackageSnapshotContextDigest(std::string_view summaryContext, std::string_view packageId,
                                  const Fs::path& packageRoot, const std::vector<PackageSnapshotDep>& upstreamDeps)
    -> Digest
{
    Hasher h;
    h.Update(k_PkgSnapshotCtxDomain);
    h.Update(std::to_string(k_StdSnapshotVersion)).Update("\n");
    h.Update(std::to_string(k_PkgSnapshotVersion)).Update("\n");
    h.Update(std::to_string(summaryContext.size())).Update(":").Update(summaryContext).Update("\n");
    h.Update(std::to_string(packageId.size())).Update(":").Update(packageId).Update("\n");
    const std::string k_RootStr = packageRoot.generic_string();
    h.Update(std::to_string(k_RootStr.size())).Update(":").Update(k_RootStr).Update("\n");
    if (k_StrictCapabilityPromises)
    {
        h.Update("strict_cap_promises=1\n");
    }
    const Digest k_SurfaceCtx =
        PackageSurfaceContextDigest(Digest{}, summaryContext, packageId, packageRoot, upstreamDeps);
    h.Update(k_SurfaceCtx.data(), k_SurfaceCtx.size());
    return h.GetDigest();
}

auto PackageInputsFresh(const PackageSnapshot& snapshot, const Fs::path& root, const Fs::path& packageRoot,
                        int64_t nowNs, std::unordered_map<std::string, Digest>& verified,
                        uint64_t* reusedValidationsOut, const std::unordered_map<std::string, Fs::path>* pkgRoots)
    -> bool
{
    const auto k_Fresh = [&](const PackageSourceInput& input, const Fs::path& base)
    {
        if (base.empty())
        {
            return false;
        }
        const Fs::path k_FullPath = base / input.m_RelPath;
        const std::string k_Key = k_FullPath.lexically_normal().generic_string();
        if (const auto k_It = verified.find(k_Key); k_It != verified.end())
        {
            if (!DigestEqual(k_It->second, input.m_SourceBlake3))
            {
                return false;
            }
            if (reusedValidationsOut != nullptr)
            {
                ++(*reusedValidationsOut);
            }
            return true;
        }
        FileStatMeta stat{};
        if (!VerifyStdSnapshotFileFresh(input.m_SourceBlake3, input.m_Stat, static_cast<uint32_t>(input.m_Stat.m_Size),
                                        input.m_StoredAtNs, k_FullPath, nowNs, stat))
        {
            return false;
        }
        verified.emplace(k_Key, input.m_SourceBlake3);
        return true;
    };
    for (const auto& input : snapshot.m_FacadeInputs)
    {
        if (!k_Fresh(input, packageRoot))
        {
            return false;
        }
    }
    for (const auto& [k_UpPkgId, k_Input] : snapshot.m_UpstreamFacadeInputs)
    {
        if (!pkgRoots)
        {
            return false;
        }
        const auto k_RootIt = pkgRoots->find(k_UpPkgId);
        if (k_RootIt == pkgRoots->end() || !k_Fresh(k_Input, k_RootIt->second))
        {
            return false;
        }
    }
    for (const auto& input : snapshot.m_StdInputs)
    {
        if (!k_Fresh(input, root))
        {
            return false;
        }
    }
    return true;
}

auto SerializePackageSnapshot(const Digest& secret, const Digest& contextDigest, std::string_view packageId,
                              const Fs::path& packageRoot, const SplitSurfaceHash& packageSurface,
                              const std::vector<PackageSnapshotDep>& upstreamDeps, const Program& program,
                              std::optional<bool> hasReplaceBit,
                              const std::unordered_map<std::string, Fs::path>* pkgRoots, std::string* failReasonOut)
    -> std::optional<std::string>
{
    const auto k_Fail = [&](const char* why) -> std::optional<std::string>
    {
        if (failReasonOut != nullptr && failReasonOut->empty())
        {
            *failReasonOut = why;
        }
        return std::nullopt;
    };
    if (!program.m_PhasesComplete || !program.m_BorrowsChecked || program.m_Units.empty() || packageId.empty() ||
        packageRoot.empty() || upstreamDeps.size() > k_PkgSnapshotMaxDeps)
    {
        return k_Fail("precondition_or_max_deps");
    }
    std::vector<PackageSnapshotDep> sortedDeps = upstreamDeps;
    std::sort(sortedDeps.begin(), sortedDeps.end(),
              [](const PackageSnapshotDep& a, const PackageSnapshotDep& b)
              {
                  return a.m_PackageId < b.m_PackageId;
              });
    for (size_t i = 0; i < sortedDeps.size(); ++i)
    {
        if (sortedDeps[i].m_PackageId.empty() || !ValidSurfaceMask(sortedDeps[i].m_ConsumedMask) ||
            sortedDeps[i].m_PackageId == packageId ||
            (i > 0 && sortedDeps[i - 1].m_PackageId == sortedDeps[i].m_PackageId))
        {
            return std::nullopt;
        }
    }

    std::unordered_set<size_t> ownedSet;
    std::vector<size_t> ownedIndices;
    for (size_t i = 0; i < program.m_Units.size(); ++i)
    {
        const auto& u = *program.m_Units[i];
        if (!u.m_ShippedStd && u.m_PackageId == packageId)
        {
            ownedSet.insert(i);
            ownedIndices.push_back(i);
        }
    }
    if (ownedIndices.empty())
    {
        return std::nullopt;
    }

    std::unordered_set<std::string> allowedExternalPkgs;
    allowedExternalPkgs.reserve(sortedDeps.size());
    for (const auto& dep : sortedDeps)
    {
        allowedExternalPkgs.insert(dep.m_PackageId);
    }
    const PtrLookup k_Ptrs = PtrLookup::BuildFiltered(program, ownedSet, true, &allowedExternalPkgs);
    std::string innerFailReason;
    const auto k_InnerBundle = SerializeSnapshotImpl(secret, contextDigest, program, packageRoot, k_Ptrs, ownedIndices,
                                                     nullptr, true, &innerFailReason);
    if (!k_InnerBundle || k_InnerBundle->size() > k_StdSnapshotMaxBytes)
    {
        if (failReasonOut != nullptr && failReasonOut->empty())
        {
            *failReasonOut = !k_InnerBundle
                                 ? (innerFailReason.empty() ? "inner_snapshot_failed" : ("inner:" + innerFailReason))
                                 : "inner_bundle_too_large";
        }
        if (const auto k_Trace = TryEnvironmentValue("AGNI_INTERNAL_TRACE_PKG_SNAP"); k_Trace && *k_Trace == "1")
        {
            std::fprintf(stderr, "[pkg-snap] serialize_snapshot_impl failed for %.*s (ok=%d reason=%s)\n",
                         static_cast<int>(packageId.size()), packageId.data(), k_InnerBundle ? 1 : 0,
                         innerFailReason.c_str());
        }
        return std::nullopt;
    }

    // A cached package can carry a concrete enum whose generic parameter
    // refers to a byte offset in a std unit. Even a private edit can shift
    // that offset. Include transitively loaded sources and bypassed facades.
    const auto& stdRoot = ShippedStdRoot();
    if (stdRoot.empty())
    {
        return std::nullopt;
    }
    std::map<std::string, PackageSourceInput> stdInputs;
    std::map<std::string, PackageSourceInput> facadeInputs;
    std::map<std::pair<std::string, std::string>, PackageSourceInput> upstreamFacadeInputs;
    const int64_t k_Stored = StdSnapshotNowNs();
    const auto k_AddInput = [&](auto& inputs, const Fs::path& base, const Fs::path& path, std::string_view text,
                                std::optional<FileStatMeta> stat)
    {
        const std::string k_Rel = path.lexically_relative(base).generic_string();
        if (!ValidExportRelPath(k_Rel) || text.size() > std::numeric_limits<uint32_t>::max())
        {
            return false;
        }
        Hasher hash;
        hash.Update(text);
        const Digest k_Digest = hash.GetDigest();
        if (const auto k_Prev = inputs.find(k_Rel); k_Prev != inputs.end())
        {
            return DigestEqual(k_Digest, k_Prev->second.m_SourceBlake3);
        }
        // Only metadata captured with the source may authorize a stat-only hit.
        // Facades retained as embedded bytes have no such read-time metadata.
        const int64_t k_StampTime = stat ? k_Stored : 0;
        if (!stat)
        {
            stat = QueryFileStat(path);
        }
        if (!stat || stat->m_Size != text.size())
        {
            return false;
        }
        inputs.emplace(k_Rel, PackageSourceInput{k_Rel, k_Digest, *stat, k_StampTime});
        return inputs.size() <= k_StdSnapshotMaxUnits;
    };
    for (const auto& u : program.m_Units)
    {
        if (u->m_ShippedStd && (!u->m_Source || !k_AddInput(stdInputs, stdRoot, u->m_Source->m_Path,
                                                            u->m_Source->m_Text, u->m_Origin.m_ReadStat)))
        {
            return std::nullopt;
        }
        for (const auto& file : u->m_Embedded)
        {
            const auto k_Rel = Fs::path(file.m_Path).lexically_relative(stdRoot);
            if (!k_Rel.empty() && *k_Rel.begin() != "..")
            {
                if (!k_AddInput(stdInputs, stdRoot, file.m_Path, file.m_Bytes, std::nullopt))
                {
                    return std::nullopt;
                }
            }
            else if (u->m_PackageId == packageId)
            {
                if (!k_AddInput(facadeInputs, packageRoot, file.m_Path, file.m_Bytes, std::nullopt))
                {
                    bool matchedUpstream = false;
                    if (pkgRoots)
                    {
                        for (const auto& [k_UpId, k_UpRoot] : *pkgRoots)
                        {
                            if (k_UpId.empty() || k_UpId == packageId || k_UpRoot.empty())
                            {
                                continue;
                            }
                            const std::string k_UpRel =
                                Fs::path(file.m_Path).lexically_relative(k_UpRoot).generic_string();
                            if (!ValidExportRelPath(k_UpRel))
                            {
                                continue;
                            }
                            if (file.m_Bytes.size() > std::numeric_limits<uint32_t>::max())
                            {
                                return std::nullopt;
                            }
                            Hasher uh;
                            uh.Update(file.m_Bytes);
                            const Digest k_UpDigest = uh.GetDigest();
                            const auto k_UpKey = std::make_pair(k_UpId, k_UpRel);
                            if (const auto k_Prev = upstreamFacadeInputs.find(k_UpKey);
                                k_Prev != upstreamFacadeInputs.end())
                            {
                                if (!DigestEqual(k_UpDigest, k_Prev->second.m_SourceBlake3))
                                {
                                    return std::nullopt;
                                }
                                matchedUpstream = true;
                                break;
                            }
                            const auto k_UpStat = QueryFileStat(file.m_Path);
                            if (!k_UpStat || k_UpStat->m_Size != file.m_Bytes.size())
                            {
                                return std::nullopt;
                            }
                            upstreamFacadeInputs.emplace(k_UpKey,
                                                         PackageSourceInput{k_UpRel, k_UpDigest, *k_UpStat, 0});
                            if (upstreamFacadeInputs.size() > k_StdSnapshotMaxUnits)
                            {
                                return std::nullopt;
                            }
                            matchedUpstream = true;
                            break;
                        }
                    }
                    if (!matchedUpstream)
                    {
                        // Never publish a package with an unbound re-export.
                        return k_Fail("unbound_reexport");
                    }
                }
            }
        }
    }

    BinWriter pw;
    pw.WriteRawString(packageId);
    pw.Bytes(packageSurface.m_Decl.data(), k_HashSize);
    pw.Bytes(packageSurface.m_Layout.data(), k_HashSize);
    pw.Bytes(packageSurface.m_BorrowExport.data(), k_HashSize);
    pw.Bytes(packageSurface.m_InlineBody.data(), k_HashSize);
    pw.WriteVarUint(sortedDeps.size());
    for (const auto& dep : sortedDeps)
    {
        pw.WriteRawString(dep.m_PackageId);
        pw.Bytes(dep.m_SurfaceKey.data(), k_HashSize);
        pw.WriteU8(dep.m_ConsumedMask);
        pw.WriteU8(dep.m_ReplaceBit ? 1u : 0u);
        pw.Bytes(dep.m_Surface.m_Decl.data(), k_HashSize);
        pw.Bytes(dep.m_Surface.m_Layout.data(), k_HashSize);
        pw.Bytes(dep.m_Surface.m_BorrowExport.data(), k_HashSize);
        pw.Bytes(dep.m_Surface.m_InlineBody.data(), k_HashSize);
    }
    for (const auto* inputs : {&stdInputs, &facadeInputs})
    {
        pw.WriteVarUint(inputs->size());
        for (const auto& [k_Unused, k_Input] : *inputs)
        {
            WriteSourceStamp(pw, k_Input);
        }
    }
    pw.WriteVarUint(upstreamFacadeInputs.size());
    for (const auto& [k_Key, k_Input] : upstreamFacadeInputs)
    {
        pw.WriteRawString(k_Key.first);
        WriteSourceStamp(pw, k_Input);
    }
    pw.WriteU32(static_cast<uint32_t>(k_InnerBundle->size()));
    pw.Bytes(k_InnerBundle->data(), k_InnerBundle->size());
    if (pw.m_Failed || k_StdSnapshotHeaderBytes + pw.m_Buf.size() > k_StdSnapshotMaxBytes)
    {
        return k_Fail("outer_bundle_too_large");
    }

    const uint32_t k_Flags =
        hasReplaceBit.has_value()
            ? (k_PkgSnapshotFlagReplaceBitKnown | (*hasReplaceBit ? k_PkgSnapshotFlagHasReplaceBit : 0u))
            : 0u;

    std::string out;
    out.reserve(k_StdSnapshotHeaderBytes + pw.m_Buf.size());
    out.append(k_PkgSnapshotMagic, sizeof(k_PkgSnapshotMagic));
    AppendU32Le(out, k_PkgSnapshotVersion);
    AppendU32Le(out, k_Flags);
    out.append(k_HashSize, '\0');
    out.append(pw.m_Buf);

    Hasher mh(secret);
    mh.Update(k_PkgSnapshotMacDomain)
        .Update(std::string_view(out.data(), 16))
        .Update(std::string_view(out.data() + k_StdSnapshotHeaderBytes, out.size() - k_StdSnapshotHeaderBytes));
    const Digest k_Mac = mh.GetDigest();
    std::memcpy(out.data() + 16, k_Mac.data(), k_HashSize);
    return out;
}

auto ParsePackageSnapshotDetailed(const Digest& secret, std::string_view expectedPackageId,
                                  const Digest& expectedContextDigest, std::string bytes, size_t maxBytes)
    -> PackageSnapshotReadResult
{
    PackageSnapshotReadResult result;
    result.m_BytesRead = bytes.size();
    result.m_Status = PackageSnapshotReadStatus::DeserializationError;
    maxBytes = std::min(maxBytes, k_StdSnapshotMaxBytes);
    if (bytes.size() < k_StdSnapshotHeaderBytes || bytes.size() > maxBytes ||
        std::memcmp(bytes.data(), k_PkgSnapshotMagic, sizeof(k_PkgSnapshotMagic)) != 0)
    {
        return result;
    }
    const uint32_t k_Version = ReadU32LeRaw(bytes.data() + 8);
    const uint32_t k_Flags = ReadU32LeRaw(bytes.data() + 12);
    const bool k_KnownFlagsOnly = (k_Flags & ~k_PkgSnapshotKnownFlagsMask) == 0u;
    const bool k_ReplaceFlagConsistent =
        ((k_Flags & k_PkgSnapshotFlagHasReplaceBit) == 0u) || ((k_Flags & k_PkgSnapshotFlagReplaceBitKnown) != 0u);
    if (k_Version != k_PkgSnapshotVersion || !k_KnownFlagsOnly || !k_ReplaceFlagConsistent)
    {
        return result;
    }
    Digest recordedMac{};
    std::memcpy(recordedMac.data(), bytes.data() + 16, k_HashSize);
    const std::string_view k_Header16(bytes.data(), 16);
    const std::string_view k_Payload(bytes.data() + k_StdSnapshotHeaderBytes, bytes.size() - k_StdSnapshotHeaderBytes);
    Hasher mh(secret);
    mh.Update(k_PkgSnapshotMacDomain).Update(k_Header16).Update(k_Payload);
    if (!DigestEqual(recordedMac, mh.GetDigest()))
    {
        return result;
    }

    BinReader r(k_Payload.data(), k_Payload.size());
    PackageSnapshot snap;
    if ((k_Flags & k_PkgSnapshotFlagReplaceBitKnown) != 0u)
    {
        snap.m_HasReplaceBit = (k_Flags & k_PkgSnapshotFlagHasReplaceBit) != 0u;
    }
    snap.m_PackageId = r.ReadRawString();
    if (r.m_Failed || snap.m_PackageId.empty())
    {
        return result;
    }
    if (!expectedPackageId.empty() && snap.m_PackageId != expectedPackageId)
    {
        result.m_Status = PackageSnapshotReadStatus::ContextMismatch;
        return result;
    }
    if (!r.ReadBytes(snap.m_PackageSurface.m_Decl.data(), k_HashSize) ||
        !r.ReadBytes(snap.m_PackageSurface.m_Layout.data(), k_HashSize) ||
        !r.ReadBytes(snap.m_PackageSurface.m_BorrowExport.data(), k_HashSize) ||
        !r.ReadBytes(snap.m_PackageSurface.m_InlineBody.data(), k_HashSize))
    {
        return result;
    }
    const size_t k_DepCount = r.Count(k_PkgSnapshotMaxDeps, 130);
    if (r.m_Failed)
    {
        return result;
    }
    snap.m_UpstreamDeps.resize(k_DepCount);
    for (size_t i = 0; i < k_DepCount; ++i)
    {
        auto& dep = snap.m_UpstreamDeps[i];
        dep.m_PackageId = r.ReadRawString();
        if (!r.ReadBytes(dep.m_SurfaceKey.data(), k_HashSize))
        {
            return result;
        }
        dep.m_ConsumedMask = r.ReadU8();
        const uint8_t k_RepByte = r.ReadU8();
        if (!r.ReadBytes(dep.m_Surface.m_Decl.data(), k_HashSize) ||
            !r.ReadBytes(dep.m_Surface.m_Layout.data(), k_HashSize) ||
            !r.ReadBytes(dep.m_Surface.m_BorrowExport.data(), k_HashSize) ||
            !r.ReadBytes(dep.m_Surface.m_InlineBody.data(), k_HashSize))
        {
            return result;
        }
        if (r.m_Failed || dep.m_PackageId.empty() || dep.m_PackageId == snap.m_PackageId ||
            !ValidSurfaceMask(dep.m_ConsumedMask) || (k_RepByte != 0 && k_RepByte != 1) ||
            (i > 0 && !(snap.m_UpstreamDeps[i - 1].m_PackageId < dep.m_PackageId)))
        {
            return result;
        }
        dep.m_ReplaceBit = (k_RepByte == 1);
    }
    for (auto* inputs : {&snap.m_StdInputs, &snap.m_FacadeInputs})
    {
        const size_t k_Count = r.Count(k_StdSnapshotMaxUnits, k_HashSize + 57);
        if (r.m_Failed)
        {
            return result;
        }
        (*inputs).resize(k_Count);
        for (size_t i = 0; i < k_Count; ++i)
        {
            auto& file = (*inputs)[i];
            if (!ReadSourceStamp(r, file) || file.m_Stat.m_Size > std::numeric_limits<uint32_t>::max() ||
                (i > 0 && (*inputs)[i - 1].m_RelPath >= file.m_RelPath))
            {
                return result;
            }
        }
    }
    {
        const size_t k_UpCount = r.Count(k_StdSnapshotMaxUnits, k_HashSize + 59);
        if (r.m_Failed)
        {
            return result;
        }
        snap.m_UpstreamFacadeInputs.resize(k_UpCount);
        for (size_t i = 0; i < k_UpCount; ++i)
        {
            auto& [upPkgId, file] = snap.m_UpstreamFacadeInputs[i];
            upPkgId = r.ReadRawString();
            if (r.m_Failed || upPkgId.empty() || upPkgId == snap.m_PackageId || !ReadSourceStamp(r, file) ||
                file.m_Stat.m_Size > std::numeric_limits<uint32_t>::max())
            {
                return result;
            }
            if (i > 0)
            {
                const auto& [k_PrevPkgId, k_PrevFile] = snap.m_UpstreamFacadeInputs[i - 1];
                if (k_PrevPkgId > upPkgId || (k_PrevPkgId == upPkgId && k_PrevFile.m_RelPath >= file.m_RelPath))
                {
                    return result;
                }
            }
        }
    }
    const uint32_t k_BundleSize = r.ReadU32();
    if (r.m_Failed || k_BundleSize < k_StdSnapshotHeaderBytes || k_BundleSize != r.Remaining())
    {
        return result;
    }
    std::string bundleBytes(k_BundleSize, '\0');
    if (!r.ReadBytes(bundleBytes.data(), k_BundleSize) || r.m_Failed || r.Remaining() != 0)
    {
        return result;
    }
    if (bundleBytes.size() >= k_StdSnapshotHeaderBytes + k_HashSize)
    {
        Digest innerCtx{};
        std::memcpy(innerCtx.data(), bundleBytes.data() + k_StdSnapshotHeaderBytes, k_HashSize);
        if (!DigestEqual(innerCtx, expectedContextDigest))
        {
            result.m_Status = InnerStdBundleHasContextMismatch(secret, expectedContextDigest, bundleBytes)
                                  ? PackageSnapshotReadStatus::ContextMismatch
                                  : PackageSnapshotReadStatus::DeserializationError;
            return result;
        }
    }
    auto parsedBundle = ParseStdSnapshot(secret, expectedContextDigest, std::move(bundleBytes), maxBytes);
    if (!parsedBundle)
    {
        return result;
    }
    snap.m_Bundle = std::move(*parsedBundle);
    result.m_Status = PackageSnapshotReadStatus::Ok;
    result.m_Snapshot = std::move(snap);
    return result;
}

auto ParsePackageSnapshot(const Digest& secret, std::string_view expectedPackageId, const Digest& expectedContextDigest,
                          std::string bytes, size_t maxBytes) -> std::optional<PackageSnapshot>
{
    auto result =
        ParsePackageSnapshotDetailed(secret, expectedPackageId, expectedContextDigest, std::move(bytes), maxBytes);
    return result.m_Status == PackageSnapshotReadStatus::Ok ? std::move(result.m_Snapshot) : std::nullopt;
}

auto ReadPackageSnapshotDetailed(const Digest& secret, std::string_view expectedPackageId,
                                 const Digest& expectedContextDigest, const Fs::path& file, size_t maxBytes)
    -> PackageSnapshotReadResult
{
    maxBytes = std::min(maxBytes, k_StdSnapshotMaxBytes);
    if (DaemonIsServerProcess())
    {
        PackageSnapshotLookup lookup;
        if (DaemonLookupPackageSnapshot(file, secret, expectedPackageId, expectedContextDigest, maxBytes, lookup))
        {
            PackageSnapshotReadResult result;
            if (lookup.m_Snapshot)
            {
                result.m_Status = PackageSnapshotReadStatus::Ok;
                result.m_FromDaemonMem = true;
                result.m_BytesRead = lookup.m_Snapshot->m_Bundle.RawView().size();
                result.m_Snapshot = std::move(lookup.m_Snapshot);
            }
            else
            {
                result.m_Status = PackageSnapshotReadStatus::Absent;
            }
            return result;
        }
        std::optional<FileStatMeta> preStat = lookup.m_Stat;
        std::optional<std::string> raw = std::move(lookup.m_FreshBytes);
        std::optional<Digest> diskDigest = lookup.m_FreshDigest;
        std::optional<FileStatMeta> postStat = lookup.m_Stat;
        if (!raw)
        {
            std::error_code ec;
            if (file.empty() || (!Fs::exists(file, ec) && !ec))
            {
                return {};
            }
            preStat = QueryFileStat(file);
            raw = ReadRegularCacheFile(file, "package snapshot file", maxBytes);
            if (!raw)
            {
                PackageSnapshotReadResult result;
                result.m_Status = ClassifyUnreadableSnapshotFile(file, maxBytes);
                return result;
            }
            postStat = QueryFileStat(file);
            diskDigest = HashBytes(*raw);
        }
        else if (!diskDigest)
        {
            diskDigest = HashBytes(*raw);
        }
        const size_t k_BytesRead = raw->size();
        auto result =
            ParsePackageSnapshotDetailed(secret, expectedPackageId, expectedContextDigest, std::move(*raw), maxBytes);
        result.m_BytesRead = k_BytesRead;
        if (result.m_Status == PackageSnapshotReadStatus::Ok && result.m_Snapshot && preStat && postStat &&
            *preStat == *postStat && diskDigest)
        {
            DaemonStorePackageSnapshot(file, secret, expectedPackageId, expectedContextDigest, *postStat, *diskDigest,
                                       *result.m_Snapshot);
        }
        return result;
    }
    std::error_code ec;
    if (file.empty() || (!Fs::exists(file, ec) && !ec))
    {
        return {};
    }
    auto raw = ReadRegularCacheFile(file, "package snapshot file", maxBytes);
    if (!raw)
    {
        PackageSnapshotReadResult result;
        result.m_Status = ClassifyUnreadableSnapshotFile(file, maxBytes);
        return result;
    }
    const size_t k_BytesRead = raw->size();
    auto result =
        ParsePackageSnapshotDetailed(secret, expectedPackageId, expectedContextDigest, std::move(*raw), maxBytes);
    result.m_BytesRead = k_BytesRead;
    return result;
}

auto ReadPackageSnapshot(const Digest& secret, std::string_view expectedPackageId, const Digest& expectedContextDigest,
                         const Fs::path& file, size_t maxBytes) -> std::optional<PackageSnapshot>
{
    auto result = ReadPackageSnapshotDetailed(secret, expectedPackageId, expectedContextDigest, file, maxBytes);
    return result.m_Status == PackageSnapshotReadStatus::Ok ? std::move(result.m_Snapshot) : std::nullopt;
}

auto WritePackageSnapshot(const Fs::path& dir, std::string_view filename, const std::string& bytes) -> bool
{
    return WriteRegularCacheFile(dir, filename, "package snapshot", bytes);
}

} // namespace Agni
