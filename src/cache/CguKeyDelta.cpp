#include "cache/CguKeyDelta.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

#include "base/Digest.hpp"
#include "base/Hash.hpp"
#include "cache/Files.hpp"
#include "platform/Environment.hpp"

namespace Agni
{

namespace Fs = std::filesystem;

namespace
{

constexpr std::string_view k_CguKeyDeltaHeader = "agni-cgu-key-delta 1\n";
constexpr std::string_view k_CguKeyDeltaMacDomain = "agni-cgu-key-delta-mac-1\n";
constexpr size_t k_DigestBytes = k_HashSize;
constexpr size_t k_CountBytes = sizeof(uint64_t);
constexpr size_t k_HeaderAndMacBytes = k_CguKeyDeltaHeader.size() + k_DigestBytes;
constexpr size_t k_BodyPrefixBytes = k_DigestBytes + 2 * k_CountBytes;
constexpr size_t k_UnitDigestTupleBytes = 3 * k_DigestBytes;
constexpr size_t k_EntryBytes = 2 * k_DigestBytes;

auto CguKeyDeltaMac(const Digest& secret, std::string_view body) -> Digest
{
    Hasher hasher(secret);
    hasher.Update(k_CguKeyDeltaMacDomain).Update(body);
    return hasher.GetDigest();
}

void AppendLe64(std::string& out, uint64_t value)
{
    char buf[8];
    for (size_t i = 0; i < 8; ++i)
    {
        buf[i] = static_cast<char>((value >> (i * 8U)) & 0xffU);
    }
    out.append(buf, sizeof(buf));
}

auto ReadLe64(const char* data) -> uint64_t
{
    uint64_t value = 0;
    for (size_t i = 0; i < 8; ++i)
    {
        const auto k_Byte = static_cast<uint64_t>(static_cast<unsigned char>(data[i]));
        value |= k_Byte << (i * 8U);
    }
    return value;
}

void AppendDigest(std::string& out, const Digest& digest)
{
    out.reserve(out.size() + digest.size());
    for (const auto k_Byte : digest)
    {
        out.push_back(static_cast<char>(k_Byte));
    }
}

auto ReadDigest(const char* data) -> Digest
{
    Digest digest{};
    std::memcpy(digest.data(), data, digest.size());
    return digest;
}

} // namespace

auto ResolveCguKeyDeltaMode() -> CguKeyDeltaMode
{
    if (const auto k_Val = TryEnvironmentValue("AGNI_INTERNAL_CGU_KEY_DELTA"); k_Val && *k_Val)
    {
        if (**k_Val == "off" || **k_Val == "0" || **k_Val == "false")
        {
            return CguKeyDeltaMode::Off;
        }
        if (**k_Val == "verify" || **k_Val == "1")
        {
            return CguKeyDeltaMode::Verify;
        }
        if (**k_Val == "use" || **k_Val == "on" || **k_Val == "true")
        {
            return CguKeyDeltaMode::Use;
        }
    }
    return CguKeyDeltaMode::Use;
}

auto FormatCguKeyDelta(const Digest& secret, const CguKeyDeltaCache& cache) -> std::optional<std::string>
{
    const size_t k_UnitCount = cache.m_UnitInputDigests.size();
    if (cache.m_UnitProviderCtxDigests.size() != k_UnitCount || cache.m_UnitSurfaceDigests.size() != k_UnitCount)
    {
        return std::nullopt;
    }
    const size_t k_EntryCount = cache.m_Entries.size();

    constexpr size_t k_FixedBytes = k_HeaderAndMacBytes + k_BodyPrefixBytes;
    if (k_CguKeyDeltaMaxBytes < k_FixedBytes)
    {
        return std::nullopt;
    }
    size_t remaining = k_CguKeyDeltaMaxBytes - k_FixedBytes;
    if (k_UnitCount > remaining / k_UnitDigestTupleBytes)
    {
        return std::nullopt;
    }
    const size_t k_UnitsTotalBytes = k_UnitCount * k_UnitDigestTupleBytes;
    remaining -= k_UnitsTotalBytes;
    if (k_EntryCount > remaining / k_EntryBytes)
    {
        return std::nullopt;
    }
    const size_t k_EntriesTotalBytes = k_EntryCount * k_EntryBytes;
    const size_t k_TotalBytes = k_FixedBytes + k_UnitsTotalBytes + k_EntriesTotalBytes;

    std::string out;
    out.reserve(k_TotalBytes);
    out.append(k_CguKeyDeltaHeader);
    out.append(k_DigestBytes, '\0'); // MAC placeholder

    AppendDigest(out, cache.m_ContextDigest);
    AppendLe64(out, static_cast<uint64_t>(k_UnitCount));
    AppendLe64(out, static_cast<uint64_t>(k_EntryCount));
    for (const auto& d : cache.m_UnitInputDigests)
    {
        AppendDigest(out, d);
    }
    for (const auto& d : cache.m_UnitProviderCtxDigests)
    {
        AppendDigest(out, d);
    }
    for (const auto& d : cache.m_UnitSurfaceDigests)
    {
        AppendDigest(out, d);
    }
    for (const auto& entry : cache.m_Entries)
    {
        AppendDigest(out, entry.m_StructureDigest);
        AppendDigest(out, entry.m_BaseKey);
    }

    const std::string_view k_Body(out.data() + k_HeaderAndMacBytes, out.size() - k_HeaderAndMacBytes);
    const Digest k_Mac = CguKeyDeltaMac(secret, k_Body);
    std::memcpy(out.data() + k_CguKeyDeltaHeader.size(), k_Mac.data(), k_Mac.size());
    return out;
}

auto ParseCguKeyDelta(const Digest& secret, std::string_view bytes, size_t maxBytes) -> std::optional<CguKeyDeltaCache>
{
    maxBytes = std::min(maxBytes, k_CguKeyDeltaMaxBytes);
    constexpr size_t k_MinBytes = k_HeaderAndMacBytes + k_BodyPrefixBytes;
    if (bytes.size() > maxBytes || bytes.size() < k_MinBytes || !bytes.starts_with(k_CguKeyDeltaHeader))
    {
        return std::nullopt;
    }

    const Digest k_RecordedMac = ReadDigest(bytes.data() + k_CguKeyDeltaHeader.size());
    const std::string_view k_Body = bytes.substr(k_HeaderAndMacBytes);
    if (!DigestEqual(k_RecordedMac, CguKeyDeltaMac(secret, k_Body)))
    {
        return std::nullopt;
    }

    const char* cursor = k_Body.data();
    CguKeyDeltaCache cache;
    cache.m_ContextDigest = ReadDigest(cursor);
    cursor += k_DigestBytes;
    const uint64_t k_UnitCountU64 = ReadLe64(cursor);
    cursor += k_CountBytes;
    const uint64_t k_EntryCountU64 = ReadLe64(cursor);
    cursor += k_CountBytes;

    size_t remaining = k_Body.size() - k_BodyPrefixBytes;
    if (k_UnitCountU64 > static_cast<uint64_t>(remaining / k_UnitDigestTupleBytes))
    {
        return std::nullopt;
    }
    const auto k_UnitCount = static_cast<size_t>(k_UnitCountU64);
    remaining -= k_UnitCount * k_UnitDigestTupleBytes;

    if (remaining % k_EntryBytes != 0 || k_EntryCountU64 != static_cast<uint64_t>(remaining / k_EntryBytes))
    {
        return std::nullopt;
    }
    const auto k_EntryCount = static_cast<size_t>(k_EntryCountU64);

    cache.m_UnitInputDigests.reserve(k_UnitCount);
    for (size_t i = 0; i < k_UnitCount; ++i)
    {
        cache.m_UnitInputDigests.push_back(ReadDigest(cursor));
        cursor += k_DigestBytes;
    }
    cache.m_UnitProviderCtxDigests.reserve(k_UnitCount);
    for (size_t i = 0; i < k_UnitCount; ++i)
    {
        cache.m_UnitProviderCtxDigests.push_back(ReadDigest(cursor));
        cursor += k_DigestBytes;
    }
    cache.m_UnitSurfaceDigests.reserve(k_UnitCount);
    for (size_t i = 0; i < k_UnitCount; ++i)
    {
        cache.m_UnitSurfaceDigests.push_back(ReadDigest(cursor));
        cursor += k_DigestBytes;
    }
    cache.m_Entries.reserve(k_EntryCount);
    for (size_t i = 0; i < k_EntryCount; ++i)
    {
        CguKeyDeltaEntry entry;
        entry.m_StructureDigest = ReadDigest(cursor);
        cursor += k_DigestBytes;
        entry.m_BaseKey = ReadDigest(cursor);
        cursor += k_DigestBytes;
        cache.m_Entries.push_back(entry);
    }
    return cache;
}

auto ReadCguKeyDelta(const Digest& secret, const Fs::path& file, size_t maxBytes) -> std::optional<CguKeyDeltaCache>
{
    maxBytes = std::min(maxBytes, k_CguKeyDeltaMaxBytes);
    const auto k_Bytes = ReadRegularCacheFile(file, "CGU key delta cache", maxBytes);
    if (!k_Bytes)
    {
        return std::nullopt;
    }
    return ParseCguKeyDelta(secret, *k_Bytes, maxBytes);
}

auto WriteCguKeyDelta(const Digest& secret, const Fs::path& file, const CguKeyDeltaCache& cache) -> bool
{
    if (file.empty() || file.filename().empty())
    {
        return false;
    }
    const auto k_Formatted = FormatCguKeyDelta(secret, cache);
    if (!k_Formatted)
    {
        return false;
    }
    const Fs::path k_Parent = file.parent_path();
    const Fs::path k_Dir = k_Parent.empty() ? Fs::path(".") : k_Parent;
    return CacheInternal::AtomicWriteFile(k_Dir, file.filename().string(), "CGU key delta cache", *k_Formatted);
}

} // namespace Agni
