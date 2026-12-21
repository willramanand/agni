#include "cache/SurfaceDependencies.hpp"

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "base/Digest.hpp"
#include "base/Hash.hpp"
#include "cache/Files.hpp"
#include "cache/RecordFields.hpp"
#include "model/SurfaceHash.hpp"
#include "platform/Files.hpp"

namespace Agni
{

namespace Fs = std::filesystem;

using CacheInternal::AtomicWriteFile;
using CacheInternal::HashField;
using CacheInternal::ParseHex;

namespace
{
constexpr std::string_view k_SurfaceDepsHeader = "crux-surface-deps 1\n";
constexpr std::string_view k_SurfaceDepsMacDomain = "crux-surface-deps-mac-1\n";

auto ParseStrictDecimal(std::string_view sv, size_t minVal, size_t maxVal) -> std::optional<size_t>
{
    if (sv.empty() || sv.size() > 20 || (sv.size() > 1 && sv.front() == '0'))
    {
        return std::nullopt;
    }
    size_t value = 0;
    const auto [k_Ptr, k_Ec] = std::from_chars(sv.data(), sv.data() + sv.size(), value);
    if (k_Ec != std::errc{} || k_Ptr != sv.data() + sv.size() || value < minVal || value > maxVal)
    {
        return std::nullopt;
    }
    return value;
}
} // namespace

auto SurfaceDepSizeBound(size_t entries) -> size_t
{
    const uint64_t k_Scaled = 256 + static_cast<uint64_t>(entries) * 340;
    return static_cast<size_t>(std::min<uint64_t>(k_Scaled, k_SurfaceDepMaxBytes));
}

auto SplitSurfaceChangedMask(const SplitSurfaceHash& prev, const SplitSurfaceHash& next) -> uint8_t
{
    uint8_t changed = 0;
    if (!DigestEqual(prev.m_Decl, next.m_Decl))
    {
        changed |= SurfaceFacetMask(SurfaceFacet::Decl);
    }
    if (!DigestEqual(prev.m_Layout, next.m_Layout))
    {
        changed |= SurfaceFacetMask(SurfaceFacet::Layout);
    }
    if (!DigestEqual(prev.m_BorrowExport, next.m_BorrowExport))
    {
        changed |= SurfaceFacetMask(SurfaceFacet::BorrowExport);
    }
    if (!DigestEqual(prev.m_InlineBody, next.m_InlineBody))
    {
        changed |= SurfaceFacetMask(SurfaceFacet::Inline);
    }
    return changed;
}

auto SurfaceDependencyMatches(const SurfaceDependency& recorded, const SplitSurfaceHash& upstream,
                              bool currentReplaceBit) -> bool
{
    if (!ValidSurfaceMask(recorded.m_ConsumedMask) || recorded.m_ReplaceBit != currentReplaceBit)
    {
        return false;
    }
    return (SplitSurfaceChangedMask(recorded.m_Surface, upstream) & recorded.m_ConsumedMask) == 0;
}

auto ConsumedSurfaceDigest(const Digest& secret, const Digest& unitKey, uint8_t consumedMask, bool replaceBit,
                           const SplitSurfaceHash& upstream) -> Digest
{
    Hasher hasher(secret);
    hasher.Update("crux-consumed-surface-1\n");
    HashField(hasher, unitKey);
    HashField(hasher, std::to_string(consumedMask));
    HashField(hasher, replaceBit ? "1" : "0");
    if ((consumedMask & SurfaceFacetMask(SurfaceFacet::Decl)) != 0)
    {
        HashField(hasher, "decl");
        HashField(hasher, upstream.m_Decl);
    }
    if ((consumedMask & SurfaceFacetMask(SurfaceFacet::Layout)) != 0)
    {
        HashField(hasher, "layout");
        HashField(hasher, upstream.m_Layout);
    }
    if ((consumedMask & SurfaceFacetMask(SurfaceFacet::BorrowExport)) != 0)
    {
        HashField(hasher, "borrow");
        HashField(hasher, upstream.m_BorrowExport);
    }
    if ((consumedMask & SurfaceFacetMask(SurfaceFacet::Inline)) != 0)
    {
        HashField(hasher, "inline");
        HashField(hasher, upstream.m_InlineBody);
    }
    return hasher.GetDigest();
}

auto CombineConsumedSurfaceKey(const Digest& secret, const std::vector<SurfaceDependency>& deps) -> Digest
{
    std::vector<SurfaceDependency> sorted = deps;
    std::sort(sorted.begin(), sorted.end(),
              [](const SurfaceDependency& a, const SurfaceDependency& b)
              {
                  return std::lexicographical_compare(a.m_UnitKey.begin(), a.m_UnitKey.end(), b.m_UnitKey.begin(),
                                                      b.m_UnitKey.end());
              });
    Hasher hasher(secret);
    hasher.Update("crux-importer-surface-key-1\n");
    HashField(hasher, std::to_string(sorted.size()));
    for (const auto& dep : sorted)
    {
        HashField(hasher,
                  ConsumedSurfaceDigest(secret, dep.m_UnitKey, dep.m_ConsumedMask, dep.m_ReplaceBit, dep.m_Surface));
    }
    return hasher.GetDigest();
}

auto FormatSurfaceDeps(const Digest& secret, const SurfaceDepManifest& manifest) -> std::optional<std::string>
{
    if (manifest.m_Deps.size() > k_SurfaceDepEntryLimit)
    {
        return std::nullopt;
    }
    std::unordered_set<std::string> seen;
    seen.reserve(manifest.m_Deps.size());
    std::string body;
    body.reserve(128 + manifest.m_Deps.size() * 340);
    body += "slot " + ToHex(manifest.m_SlotKey) + '\n';
    body += "deps " + std::to_string(manifest.m_Deps.size()) + '\n';
    for (const auto& dep : manifest.m_Deps)
    {
        if (!ValidSurfaceMask(dep.m_ConsumedMask) ||
            !seen.emplace(reinterpret_cast<const char*>(dep.m_UnitKey.data()), dep.m_UnitKey.size()).second)
        {
            return std::nullopt;
        }
        body += "sdep " + ToHex(dep.m_UnitKey) + ' ' + std::to_string(static_cast<unsigned>(dep.m_ConsumedMask)) + ' ' +
                (dep.m_ReplaceBit ? '1' : '0') + ' ' + ToHex(dep.m_Surface.m_Decl) + ' ' +
                ToHex(dep.m_Surface.m_Layout) + ' ' + ToHex(dep.m_Surface.m_BorrowExport) + ' ' +
                ToHex(dep.m_Surface.m_InlineBody) + '\n';
    }
    if (k_SurfaceDepsHeader.size() + 69 + body.size() > k_SurfaceDepMaxBytes)
    {
        return std::nullopt;
    }
    Hasher macHasher(secret);
    macHasher.Update(k_SurfaceDepsMacDomain).Update(body);
    return std::string(k_SurfaceDepsHeader) + "mac " + ToHex(macHasher.GetDigest()) + '\n' + body;
}

auto ParseSurfaceDeps(const Digest& secret, std::string_view bytes, size_t maxBytes)
    -> std::optional<SurfaceDepManifest>
{
    if (bytes.size() > maxBytes || bytes.size() > k_SurfaceDepMaxBytes || !bytes.starts_with(k_SurfaceDepsHeader))
    {
        return std::nullopt;
    }
    bytes.remove_prefix(k_SurfaceDepsHeader.size());
    constexpr std::string_view k_MacTag = "mac ";
    if (bytes.size() < k_MacTag.size() + 64 + 1 || !bytes.starts_with(k_MacTag) || bytes[k_MacTag.size() + 64] != '\n')
    {
        return std::nullopt;
    }
    const auto k_Recorded = ParseHex(bytes.substr(k_MacTag.size(), 64));
    if (!k_Recorded)
    {
        return std::nullopt;
    }
    bytes.remove_prefix(k_MacTag.size() + 64 + 1);
    Hasher macHasher(secret);
    macHasher.Update(k_SurfaceDepsMacDomain).Update(bytes);
    if (!DigestEqual(*k_Recorded, macHasher.GetDigest()))
    {
        return std::nullopt;
    }

    const auto k_NextLine = [&](std::string_view& line) -> bool
    {
        const size_t k_Nl = bytes.find('\n');
        if (k_Nl == std::string_view::npos)
        {
            return false;
        }
        line = bytes.substr(0, k_Nl);
        bytes.remove_prefix(k_Nl + 1);
        return true;
    };
    auto takeTok = [](std::string_view& cur) -> std::optional<std::string_view>
    {
        if (cur.empty())
        {
            return std::nullopt;
        }
        const size_t k_Sp = cur.find(' ');
        if (k_Sp == std::string_view::npos)
        {
            auto out = cur;
            cur = {};
            return out;
        }
        auto out = cur.substr(0, k_Sp);
        cur.remove_prefix(k_Sp + 1);
        return out;
    };
    const auto k_TakeDigest = [&](std::string_view& cur) -> std::optional<Digest>
    {
        const auto k_Tok = takeTok(cur);
        return k_Tok ? ParseHex(*k_Tok) : std::nullopt;
    };

    SurfaceDepManifest out;
    std::string_view line;
    if (!k_NextLine(line) || !line.starts_with("slot "))
    {
        return std::nullopt;
    }
    line.remove_prefix(5);
    const auto k_Slot = ParseHex(line);
    if (!k_Slot)
    {
        return std::nullopt;
    }
    out.m_SlotKey = *k_Slot;

    if (!k_NextLine(line) || !line.starts_with("deps "))
    {
        return std::nullopt;
    }
    line.remove_prefix(5);
    const auto k_Count = ParseStrictDecimal(line, 0, k_SurfaceDepEntryLimit);
    if (!k_Count || *k_Count > bytes.size() / 320)
    {
        return std::nullopt;
    }
    out.m_Deps.reserve(*k_Count);

    std::unordered_set<std::string> seen;
    seen.reserve(*k_Count);
    for (size_t i = 0; i < *k_Count; ++i)
    {
        if (!k_NextLine(line) || !line.starts_with("sdep "))
        {
            return std::nullopt;
        }
        line.remove_prefix(5);
        const auto k_UnitKey = k_TakeDigest(line);
        const auto k_MaskTok = takeTok(line);
        const auto k_RepTok = takeTok(line);
        const auto k_Decl = k_TakeDigest(line);
        const auto k_Layout = k_TakeDigest(line);
        const auto k_BorrowExport = k_TakeDigest(line);
        const auto k_InlineBody = k_TakeDigest(line);
        if (!k_UnitKey || !k_MaskTok || !k_RepTok || !k_Decl || !k_Layout || !k_BorrowExport || !k_InlineBody ||
            !line.empty())
        {
            return std::nullopt;
        }
        const auto k_Mask = ParseStrictDecimal(*k_MaskTok, 1, SurfaceFacetMask(SurfaceFacet::All));
        if (!k_Mask || !ValidSurfaceMask(static_cast<uint8_t>(*k_Mask)) || (*k_RepTok != "0" && *k_RepTok != "1"))
        {
            return std::nullopt;
        }
        if (!seen.emplace(reinterpret_cast<const char*>(k_UnitKey->data()), k_UnitKey->size()).second)
        {
            return std::nullopt;
        }
        SurfaceDependency dep;
        dep.m_UnitKey = *k_UnitKey;
        dep.m_ConsumedMask = static_cast<uint8_t>(*k_Mask);
        dep.m_ReplaceBit = (*k_RepTok == "1");
        dep.m_Surface = {*k_Decl, *k_Layout, *k_BorrowExport, *k_InlineBody};
        out.m_Deps.push_back(dep);
    }
    if (!bytes.empty())
    {
        return std::nullopt;
    }
    return out;
}

auto ReadSurfaceDeps(const Digest& secret, const Fs::path& file, size_t maxBytes) -> std::optional<SurfaceDepManifest>
{
    maxBytes = std::min(maxBytes, k_SurfaceDepMaxBytes);
    if (file.empty())
    {
        return std::nullopt;
    }
    const Fs::path k_Parent = file.parent_path();
    if (!k_Parent.empty())
    {
        if (!TryRequireNoLinks(k_Parent, file.filename(), "surface dependency file"))
        {
            return std::nullopt;
        }
    }
    const auto k_Read = ReadBounded(file, maxBytes);
    if (k_Read.m_Status != BoundedRead::Status::Ok)
    {
        return std::nullopt;
    }
    return ParseSurfaceDeps(secret, k_Read.m_Text, maxBytes);
}

auto WriteSurfaceDeps(const Digest& secret, const Fs::path& dir, const SurfaceDepManifest& manifest) -> bool
{
    const auto k_Formatted = FormatSurfaceDeps(secret, manifest);
    if (!k_Formatted)
    {
        return false;
    }
    return AtomicWriteFile(dir, ToHex(manifest.m_SlotKey) + ".sdep", "surface dependency", *k_Formatted);
}

auto PackageSurfaceContextDigest(const Digest& secret, std::string_view summaryContext, std::string_view packageId,
                                 const Fs::path& packageRoot, const std::vector<PackageSnapshotDep>& upstreamDeps)
    -> Digest
{
    std::vector<PackageSnapshotDep> sorted = upstreamDeps;
    std::sort(sorted.begin(), sorted.end(),
              [](const PackageSnapshotDep& a, const PackageSnapshotDep& b)
              {
                  return a.m_PackageId < b.m_PackageId;
              });
    Hasher hasher(secret);
    hasher.Update("crux-pkg-snapshot-ctx-1\n");
    HashField(hasher, summaryContext);
    HashField(hasher, packageId);
    HashField(hasher, packageRoot.generic_string());
    HashField(hasher, std::to_string(sorted.size()));
    for (const auto& dep : sorted)
    {
        HashField(hasher, dep.m_PackageId);
        HashField(hasher,
                  ConsumedSurfaceDigest(secret, dep.m_SurfaceKey, dep.m_ConsumedMask, dep.m_ReplaceBit, dep.m_Surface));
    }
    return hasher.GetDigest();
}

auto PackageSnapshotDepsMatch(const std::vector<PackageSnapshotDep>& recorded,
                              const std::unordered_map<std::string, std::pair<SplitSurfaceHash, bool>>& upstreamStates)
    -> bool
{
    for (const auto& dep : recorded)
    {
        const auto k_It = upstreamStates.find(dep.m_PackageId);
        if (k_It == upstreamStates.end())
        {
            return false;
        }
        const SurfaceDependency k_Rec{dep.m_SurfaceKey, dep.m_ConsumedMask, dep.m_ReplaceBit, dep.m_Surface};
        if (!SurfaceDependencyMatches(k_Rec, k_It->second.first, k_It->second.second))
        {
            return false;
        }
    }
    return true;
}

} // namespace Agni
