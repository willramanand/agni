#include "cache/Manifest.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

#include "base/Digest.hpp"
#include "base/Hash.hpp"
#include "cache/RecordFields.hpp"
#include "platform/Files.hpp"

namespace Agni
{

namespace Fs = std::filesystem;

using CacheInternal::k_HexSize;
using CacheInternal::ParseHex;
using CacheInternal::ParseSize;

namespace
{

constexpr std::string_view k_ManifestHeader = "agni-cgu-manifest 4\n";
constexpr std::string_view k_ManifestMacDomain = "agni-cgu-manifest-mac-1\n";
auto ManifestMac(const Digest& secret, std::string_view body) -> Digest
{
    Hasher hasher(secret);
    hasher.Update(k_ManifestMacDomain).Update(body);
    return hasher.GetDigest();
}
struct DigestHash
{
    auto operator()(const Digest& d) const noexcept -> size_t
    {
        size_t h = 0;
        for (size_t i = 0; i < sizeof(size_t) && i < d.size(); ++i)
        {
            h = (h << 8U) | d[i];
        }
        return h;
    }
};

} // namespace

auto FormatManifest(const Digest& secret, const Manifest& manifest) -> std::optional<std::string>
{
    if (manifest.m_Cgus.size() > k_ManifestEntryLimit)
    {
        return std::nullopt;
    }
    std::string body;
    body.reserve(manifest.m_Cgus.size() * (4 + 2 * k_HexSize + 16) + 4 + k_HexSize + 1);
    for (const auto& entry : manifest.m_Cgus)
    {
        body += "cgu " + ToHex(entry.m_Key) + ' ' + ToHex(entry.m_Digest) + ' ' + std::to_string(entry.m_Size) + '\n';
    }
    body += "exe " + ToHex(manifest.m_Executable) + '\n';
    return std::string(k_ManifestHeader) + "mac " + ToHex(ManifestMac(secret, body)) + '\n' + body;
}
auto ManifestRetention(size_t cgus) -> size_t
{
    constexpr size_t k_Floor = 4096;
    constexpr size_t k_Ceiling = k_ManifestRetentionCeiling;
    return std::min(k_Ceiling, std::max(k_Floor, cgus > k_Ceiling ? k_Ceiling : 4 * cgus));
}
auto NextManifest(const std::vector<ManifestEntry>& current, const Digest& executable, const Manifest* previous)
    -> Manifest
{
    Manifest next;
    next.m_Executable = executable;
    // Keys are distinct per CGU (the unit path is keyed); a repeat would make the
    // manifest unreadable (parse_manifest refuses duplicates), so only the first
    // is kept.
    const size_t k_Retention = ManifestRetention(current.size());
    next.m_Cgus.reserve(std::min(k_Retention, current.size() + (previous ? previous->m_Cgus.size() : 0)));
    std::unordered_set<Digest, DigestHash> kept;
    kept.reserve(next.m_Cgus.capacity() + 1);
    for (const auto& entry : current)
    {
        if (kept.insert(entry.m_Key).second)
        {
            next.m_Cgus.push_back(entry);
        }
    }
    if (previous)
    {
        const size_t k_RetainedCap = ManifestRetention(next.m_Cgus.size());
        for (const auto& entry : previous->m_Cgus)
        {
            if (next.m_Cgus.size() >= k_RetainedCap)
            {
                break;
            }
            if (kept.insert(entry.m_Key).second)
            {
                next.m_Cgus.push_back(entry);
            }
        }
    }
    return next;
}
auto ParseManifest(const Digest& secret, std::string_view bytes, size_t maxEntries) -> std::optional<Manifest>
{
    maxEntries = std::min(maxEntries, k_ManifestEntryLimit);
    if (bytes.size() > ManifestSizeBound(maxEntries) || !bytes.starts_with(k_ManifestHeader))
    {
        return std::nullopt;
    }
    bytes.remove_prefix(k_ManifestHeader.size());
    constexpr std::string_view k_MacTag = "mac ";
    if (bytes.size() < k_MacTag.size() + k_HexSize + 1 || !bytes.starts_with(k_MacTag) ||
        bytes[k_MacTag.size() + k_HexSize] != '\n')
    {
        return std::nullopt;
    }
    const auto k_Recorded = ParseHex(bytes.substr(k_MacTag.size(), k_HexSize));
    if (!k_Recorded)
    {
        return std::nullopt;
    }
    bytes.remove_prefix(k_MacTag.size() + k_HexSize + 1);
    // Authenticate before parsing: an unauthenticated body is never interpreted.
    if (!DigestEqual(*k_Recorded, ManifestMac(secret, bytes)))
    {
        return std::nullopt;
    }
    Manifest manifest;
    const size_t k_Est = std::min(maxEntries, bytes.size() / 138 + 1);
    manifest.m_Cgus.reserve(k_Est);
    std::unordered_set<Digest, DigestHash> seen;
    seen.reserve(k_Est);
    while (true)
    {
        const auto k_End = bytes.find('\n');
        if (k_End == std::string_view::npos)
        {
            return std::nullopt;
        }
        const auto k_Line = bytes.substr(0, k_End);
        bytes.remove_prefix(k_End + 1);
        if (k_Line.starts_with("exe "))
        {
            const auto k_Executable = ParseHex(k_Line.substr(4));
            if (!k_Executable || !bytes.empty())
            {
                return std::nullopt;
            }
            manifest.m_Executable = *k_Executable;
            return manifest;
        }
        // "cgu " + key + ' ' + digest + ' ' + size
        constexpr size_t k_Fixed = 4 + k_HexSize + 1 + k_HexSize + 1;
        if (!k_Line.starts_with("cgu ") || k_Line.size() <= k_Fixed || k_Line[4 + k_HexSize] != ' ' ||
            k_Line[k_Fixed - 1] != ' ' || manifest.m_Cgus.size() >= maxEntries)
        {
            return std::nullopt;
        }
        const auto k_Key = ParseHex(k_Line.substr(4, k_HexSize));
        const auto k_Digest = ParseHex(k_Line.substr(4 + k_HexSize + 1, k_HexSize));
        const auto k_Size = ParseSize(k_Line.substr(k_Fixed));
        if (!k_Key || !k_Digest || !k_Size || !seen.insert(*k_Key).second)
        {
            return std::nullopt;
        }
        manifest.m_Cgus.push_back({*k_Key, *k_Digest, *k_Size});
    }
}
auto ReadManifest(const Digest& secret, const Fs::path& file, size_t maxEntries) -> std::optional<Manifest>
{
    maxEntries = std::min(maxEntries, k_ManifestEntryLimit);
    const auto k_Read = ReadBounded(file, ManifestSizeBound(maxEntries));
    if (k_Read.m_Status != BoundedRead::Status::Ok)
    {
        return std::nullopt;
    }
    return ParseManifest(secret, k_Read.m_Text, maxEntries);
}

namespace
{
constexpr std::string_view k_CopiesHeader = "agni-cgu-copies 1\n";
auto CopiesMac(const Digest& secret, std::string_view body) -> Digest
{
    Hasher hasher(secret);
    hasher.Update("agni-cgu-copies-mac-1\n").Update(body);
    return hasher.GetDigest();
}
// "base " + hex + ' ' + count + '\n', then "fn " + name + '\n' per callee.
auto CopyRecordSize(const CopyRecord& record) -> size_t
{
    size_t size = 5 + k_HexSize + 1 + std::to_string(record.m_Callees.size()).size() + 1;
    for (const auto& name : record.m_Callees)
    {
        size += 3 + name.size() + 1;
    }
    return size;
}
// A record format_copies can write and parse_copies reads back: names strictly
// ascending, non-empty, no '\n'.
auto WellFormed(const CopyRecord& record) -> bool
{
    for (size_t i = 0; i < record.m_Callees.size(); ++i)
    {
        const auto& name = record.m_Callees[i];
        if (name.empty() || name.find('\n') != std::string::npos || (i > 0 && !(record.m_Callees[i - 1] < name)))
        {
            return false;
        }
    }
    return true;
}
} // namespace
auto CopiesSizeBound(size_t cgus) -> size_t
{
    constexpr size_t k_Floor = size_t{16} << 20U;
    constexpr size_t k_PerCgu = size_t{64} << 10U;
    const size_t k_Limit = std::numeric_limits<size_t>::max() / k_PerCgu;
    return std::max(k_Floor, (cgus > k_Limit ? k_Limit : cgus) * k_PerCgu);
}
auto FormatCopies(const Digest& secret, const std::vector<CopyRecord>& records) -> std::string
{
    std::string body;
    for (const auto& record : records)
    {
        body += "base " + ToHex(record.m_Base) + ' ' + std::to_string(record.m_Callees.size()) + '\n';
        for (const auto& name : record.m_Callees)
        {
            body += "fn ";
            body += name;
            body += '\n';
        }
    }
    return std::string(k_CopiesHeader) + "mac " + ToHex(CopiesMac(secret, body)) + '\n' + body;
}
auto NextCopies(const std::vector<CopyRecord>& current, const std::vector<CopyRecord>* previous, size_t cgus)
    -> std::optional<std::vector<CopyRecord>>
{
    const size_t k_Bound = CopiesSizeBound(cgus);
    size_t size = k_CopiesHeader.size() + 4 + k_HexSize + 1;
    std::vector<CopyRecord> next;
    std::set<Digest> kept;
    for (const auto& record : current)
    {
        // A repeated base (never: the unit path is keyed) or a name the grammar
        // cannot hold would make the file unreadable, so neither is written.
        if (!WellFormed(record) || !kept.insert(record.m_Base).second)
        {
            continue;
        }
        const size_t k_More = CopyRecordSize(record);
        if (k_More > k_Bound - size)
        {
            return std::nullopt;
        }
        size += k_More;
        next.push_back(record);
    }
    if (previous)
    {
        const size_t k_Retention = ManifestRetention(cgus);
        for (const auto& record : *previous)
        {
            if (next.size() >= k_Retention)
            {
                break;
            }
            if (!WellFormed(record) || kept.contains(record.m_Base))
            {
                continue;
            }
            const size_t k_More = CopyRecordSize(record);
            if (k_More > k_Bound - size)
            {
                break;
            }
            kept.insert(record.m_Base);
            size += k_More;
            next.push_back(record);
        }
    }
    return next;
}
auto ParseCopies(const Digest& secret, std::string_view bytes, size_t maxBytes)
    -> std::optional<std::vector<CopyRecord>>
{
    if (bytes.size() > maxBytes || !bytes.starts_with(k_CopiesHeader))
    {
        return std::nullopt;
    }
    bytes.remove_prefix(k_CopiesHeader.size());
    constexpr std::string_view k_MacTag = "mac ";
    if (bytes.size() < k_MacTag.size() + k_HexSize + 1 || !bytes.starts_with(k_MacTag) ||
        bytes[k_MacTag.size() + k_HexSize] != '\n')
    {
        return std::nullopt;
    }
    const auto k_Recorded = ParseHex(bytes.substr(k_MacTag.size(), k_HexSize));
    if (!k_Recorded)
    {
        return std::nullopt;
    }
    bytes.remove_prefix(k_MacTag.size() + k_HexSize + 1);
    // Authenticate before parsing: an unauthenticated body is never interpreted.
    if (!DigestEqual(*k_Recorded, CopiesMac(secret, bytes)))
    {
        return std::nullopt;
    }
    std::vector<CopyRecord> records;
    std::set<Digest> seen;
    const auto k_NextLine = [&]() -> std::optional<std::string_view>
    {
        const auto k_End = bytes.find('\n');
        if (k_End == std::string_view::npos)
        {
            return std::nullopt;
        }
        const auto k_Line = bytes.substr(0, k_End);
        bytes.remove_prefix(k_End + 1);
        return k_Line;
    };
    while (!bytes.empty())
    {
        // "base " + key + ' ' + count
        const auto k_Line = k_NextLine();
        constexpr size_t k_Fixed = 5 + k_HexSize + 1;
        if (!k_Line || !k_Line->starts_with("base ") || k_Line->size() <= k_Fixed || (*k_Line)[k_Fixed - 1] != ' ')
        {
            return std::nullopt;
        }
        const auto k_Base = ParseHex(k_Line->substr(5, k_HexSize));
        // A count is bounded by the bytes left (each name line takes >= 5), so a
        // forged count never reserves or loops past the file.
        const auto k_Count = ParseSize(k_Line->substr(k_Fixed));
        if (!k_Base || !k_Count || *k_Count > bytes.size() / 5 || !seen.insert(*k_Base).second)
        {
            return std::nullopt;
        }
        CopyRecord record{*k_Base, {}};
        record.m_Callees.reserve(static_cast<size_t>(*k_Count));
        for (uint64_t i = 0; i < *k_Count; ++i)
        {
            const auto k_Name = k_NextLine();
            if (!k_Name || !k_Name->starts_with("fn ") || k_Name->size() == 3)
            {
                return std::nullopt;
            }
            const auto k_Text = k_Name->substr(3);
            if (!record.m_Callees.empty() && !(record.m_Callees.back() < k_Text))
            {
                return std::nullopt;
            }
            record.m_Callees.emplace_back(k_Text);
        }
        records.push_back(std::move(record));
    }
    return records;
}
auto ReadCopies(const Digest& secret, const Fs::path& file, size_t maxBytes) -> std::optional<std::vector<CopyRecord>>
{
    const auto k_Read = ReadBounded(file, maxBytes);
    if (k_Read.m_Status != BoundedRead::Status::Ok)
    {
        return std::nullopt;
    }
    return ParseCopies(secret, k_Read.m_Text, maxBytes);
}

} // namespace Agni
