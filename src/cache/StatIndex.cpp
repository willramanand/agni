#include "cache/StatIndex.hpp"

#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_set>
#include <utility>
#include <vector>

#include "base/Digest.hpp"
#include "base/FileMetadata.hpp"
#include "base/Hash.hpp"
#include "cache/ProductStream.hpp"
#include "cache/Products.hpp"
#include "cache/RecordFields.hpp"
#include "daemon/MetadataCache.hpp"
#include "platform/Environment.hpp"
#include "platform/FileStat.hpp"
#include "platform/Files.hpp"
#include "source/FilesystemProbe.hpp"

#ifdef _WIN32
#include <process.h>

#include <thread>
#else
#include <unistd.h>
#endif

namespace Agni
{

namespace Fs = std::filesystem;

using CacheInternal::k_HexSize;
using CacheInternal::ParseHex;
using CacheInternal::StreamFile;

auto MatchesCachedProduct(const Digest& secret, StatIndex* statIndex, const Fs::path& path, std::uint64_t limit,
                          const FileDigest& expected) -> bool
{
    const auto k_Actual = statIndex ? statIndex->ProductDigestOf(path, limit) : FileProductDigest(secret, path, limit);
    return k_Actual && k_Actual->m_Size == expected.m_Size && DigestEqual(k_Actual->m_Digest, expected.m_Digest);
}

namespace
{
constexpr std::string_view k_StatIndexHeader = "agni-stat-index-2\n";
constexpr std::string_view k_StatIndexMacDomain = "agni-stat-index-mac-2\n";

auto StatIndexMac(const Digest& secret, std::string_view body) -> Digest
{
    Hasher hasher(secret);
    hasher.Update(k_StatIndexMacDomain).Update(body);
    return hasher.GetDigest();
}

auto ParseU64Strict(std::string_view text) -> std::optional<uint64_t>
{
    if (text.empty() || text.size() > 20 || (text.size() > 1 && text[0] == '0'))
    {
        return std::nullopt;
    }
    uint64_t value = 0;
    const auto [k_Ptr, k_Ec] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (k_Ec != std::errc{} || k_Ptr != text.data() + text.size())
    {
        return std::nullopt;
    }
    return value;
}

auto ParseI64Strict(std::string_view text) -> std::optional<int64_t>
{
    if (text.empty() || text.size() > 20)
    {
        return std::nullopt;
    }
    const bool k_Neg = text[0] == '-';
    const std::string_view k_Digits = k_Neg ? text.substr(1) : text;
    if (k_Digits.empty() || (k_Digits.size() > 1 && k_Digits[0] == '0') || (k_Neg && k_Digits == "0"))
    {
        return std::nullopt;
    }
    int64_t value = 0;
    const auto [k_Ptr, k_Ec] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (k_Ec != std::errc{} || k_Ptr != text.data() + text.size())
    {
        return std::nullopt;
    }
    return value;
}

auto WallNowNs() -> int64_t
{
    const auto k_Now = std::chrono::system_clock::now().time_since_epoch();
    return std::chrono::duration_cast<std::chrono::nanoseconds>(k_Now).count();
}

auto StatIsClean(const FileStatMeta& st, int64_t nowNs) -> bool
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

auto StatNextLine(std::string_view& bytes) -> std::optional<std::string_view>
{
    const auto k_End = bytes.find('\n');
    if (k_End == std::string_view::npos)
    {
        return std::nullopt;
    }
    const auto k_Line = bytes.substr(0, k_End);
    bytes.remove_prefix(k_End + 1);
    return k_Line;
}

auto StatNextWord(std::string_view& line) -> std::optional<std::string_view>
{
    const auto k_End = line.find(' ');
    if (k_End == std::string_view::npos)
    {
        return std::nullopt;
    }
    const auto k_Token = line.substr(0, k_End);
    line.remove_prefix(k_End + 1);
    return k_Token;
}
} // namespace

auto StatIndexBypassed() -> bool
{
    const auto k_Verify = TryEnvironmentValue("AGNI_INTERNAL_VERIFY_INCREMENTAL");
    const auto k_NoCache = TryEnvironmentValue("AGNI_INTERNAL_NO_STAT_CACHE");
    return (k_Verify && *k_Verify == "1") || (k_NoCache && *k_NoCache == "1");
}

auto FormatStatIndex(const Digest& secret, const std::vector<StatIndexEntry>& entries, size_t maxBytes)
    -> std::optional<std::string>
{
    const size_t k_Limit = std::min(maxBytes, k_StatIndexMaxBytes);
    if (entries.size() > k_StatIndexEntryLimit)
    {
        return std::nullopt;
    }
    std::string body = "count " + std::to_string(entries.size()) + '\n';
    for (const auto& entry : entries)
    {
        if (entry.m_Path.empty() || entry.m_Path.find('\n') != std::string::npos)
        {
            return std::nullopt;
        }
        body += "e " + std::to_string(entry.m_Stat.m_Dev) + ' ' + std::to_string(entry.m_Stat.m_FileIdLo) + ' ' +
                std::to_string(entry.m_Stat.m_FileIdHi) + ' ' + std::to_string(entry.m_Stat.m_Size) + ' ' +
                std::to_string(entry.m_Stat.m_MtimeNs) + ' ' + std::to_string(entry.m_Stat.m_CtimeNs) + ' ' +
                ToHex(entry.m_Blake3Digest) + ' ' + ToHex(entry.m_ProductDigest) + ' ' +
                std::to_string(entry.m_Path.size()) + ':' + entry.m_Path + '\n';
        if (k_StatIndexHeader.size() + 4 + k_HexSize + 1 + body.size() > k_Limit)
        {
            return std::nullopt;
        }
    }
    std::string text = std::string(k_StatIndexHeader) + "mac " + ToHex(StatIndexMac(secret, body)) + '\n' + body;
    if (text.size() > k_Limit)
    {
        return std::nullopt;
    }
    return text;
}

auto ParseStatIndex(const Digest& secret, std::string_view bytes, size_t maxBytes)
    -> std::optional<std::vector<StatIndexEntry>>
{
    const size_t k_Limit = std::min(maxBytes, k_StatIndexMaxBytes);
    if (bytes.size() > k_Limit || !bytes.starts_with(k_StatIndexHeader))
    {
        return std::nullopt;
    }
    bytes.remove_prefix(k_StatIndexHeader.size());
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
    if (!DigestEqual(*k_Recorded, StatIndexMac(secret, bytes)))
    {
        return std::nullopt;
    }
    const auto k_CountLine = StatNextLine(bytes);
    if (!k_CountLine || !k_CountLine->starts_with("count "))
    {
        return std::nullopt;
    }
    const auto k_Count = ParseU64Strict(k_CountLine->substr(6));
    // Minimum entry line is "e 0 0 0 0 0 0 <64hex> <64hex> 1:a\n" = 148 bytes.
    constexpr size_t k_MinEntryBytes = 148;
    if (!k_Count || *k_Count > k_StatIndexEntryLimit || *k_Count > bytes.size() / k_MinEntryBytes)
    {
        return std::nullopt;
    }
    std::vector<StatIndexEntry> out;
    out.reserve(static_cast<size_t>(*k_Count));
    std::unordered_set<std::string> seen;
    seen.reserve(static_cast<size_t>(*k_Count));
    for (uint64_t i = 0; i < *k_Count; ++i)
    {
        auto line = StatNextLine(bytes);
        if (!line || !line->starts_with("e "))
        {
            return std::nullopt;
        }
        line->remove_prefix(2);
        const auto k_DevS = StatNextWord(*line);
        const auto k_IdLoS = StatNextWord(*line);
        const auto k_IdHiS = StatNextWord(*line);
        const auto k_SizeS = StatNextWord(*line);
        const auto k_MtimeS = StatNextWord(*line);
        const auto k_CtimeS = StatNextWord(*line);
        const auto k_RawS = StatNextWord(*line);
        const auto k_ProdS = StatNextWord(*line);
        if (!k_DevS || !k_IdLoS || !k_IdHiS || !k_SizeS || !k_MtimeS || !k_CtimeS || !k_RawS || !k_ProdS)
        {
            return std::nullopt;
        }
        const auto k_Dev = ParseU64Strict(*k_DevS);
        const auto k_IdLo = ParseU64Strict(*k_IdLoS);
        const auto k_IdHi = ParseU64Strict(*k_IdHiS);
        const auto k_Size = ParseU64Strict(*k_SizeS);
        const auto k_Mtime = ParseI64Strict(*k_MtimeS);
        const auto k_Ctime = ParseI64Strict(*k_CtimeS);
        const auto k_Raw = ParseHex(*k_RawS);
        const auto k_Prod = ParseHex(*k_ProdS);
        const auto k_Colon = line->find(':');
        if (!k_Dev || !k_IdLo || !k_IdHi || !k_Size || !k_Mtime || !k_Ctime || !k_Raw || !k_Prod ||
            k_Colon == std::string_view::npos)
        {
            return std::nullopt;
        }
        const auto k_PathLen = ParseU64Strict(line->substr(0, k_Colon));
        if (!k_PathLen || *k_PathLen == 0 || *k_PathLen != line->size() - k_Colon - 1)
        {
            return std::nullopt;
        }
        std::string path(line->substr(k_Colon + 1));
        if (!seen.insert(path).second)
        {
            return std::nullopt;
        }
        out.push_back(
            StatIndexEntry{std::move(path), {*k_Dev, *k_IdLo, *k_IdHi, *k_Size, *k_Mtime, *k_Ctime}, *k_Raw, *k_Prod});
    }
    if (!bytes.empty())
    {
        return std::nullopt;
    }
    return out;
}

StatIndex::StatIndex(const Digest& secret, Fs::path file, bool bypass)
    : m_Secret(secret), m_File(std::move(file)), m_Bypass(bypass || StatIndexBypassed())
{
    if (m_Bypass || m_File.empty())
    {
        return;
    }
    if (DaemonLookupStatIndex(m_File, m_Secret, m_Entries))
    {
        return;
    }
    std::error_code ec;
    if (!Fs::is_regular_file(Fs::symlink_status(m_File, ec)) || ec)
    {
        return;
    }
    const auto k_Read = ReadBounded(m_File, k_StatIndexMaxBytes);
    if (k_Read.m_Status != BoundedRead::Status::Ok)
    {
        return;
    }
    if (auto parsed = ParseStatIndex(m_Secret, k_Read.m_Text, k_StatIndexMaxBytes))
    {
        m_Entries.reserve(parsed->size());
        for (auto& entry : *parsed)
        {
            std::string key = entry.m_Path;
            m_Entries.emplace(std::move(key), std::move(entry));
        }
        DaemonStoreStatIndex(m_File, m_Secret, m_Entries);
    }
}

auto StatIndex::Resolve(const Fs::path& file, uint64_t limit, bool* hit, uint64_t* bytesStreamed)
    -> std::optional<StatIndex::DualResult>
{
    if (hit)
    {
        *hit = false;
    }
    std::string key;
    std::optional<FileStatMeta> stBefore;
    if (!m_Bypass)
    {
        stBefore = QueryFileStat(file);
        if (stBefore)
        {
            if (stBefore->m_Size > limit)
            {
                return std::nullopt;
            }
            const int64_t k_NowNs = WallNowNs();
            if (StatIsClean(*stBefore, k_NowNs))
            {
                key = ProbePathBytes(file.lexically_normal());
                const std::shared_lock<std::shared_mutex> k_Lock(m_Mu);
                if (const auto k_Found = m_Entries.find(key);
                    k_Found != m_Entries.end() && k_Found->second.m_Stat == *stBefore)
                {
                    if (hit)
                    {
                        *hit = true;
                    }
                    return DualResult{stBefore->m_Size, k_Found->second.m_Blake3Digest,
                                      k_Found->second.m_ProductDigest};
                }
            }
        }
    }
    Hasher raw;
    Hasher prod(m_Secret);
    prod.Update("agni-file-1\n");
    const auto k_Streamed = StreamFile(raw, file, limit, &prod, bytesStreamed);
    if (!k_Streamed || k_Streamed->m_More)
    {
        return std::nullopt;
    }
    const Digest k_RawDigest = raw.GetDigest();
    const Digest k_ProdDigest = prod.GetDigest();
    if (!m_Bypass && stBefore)
    {
        if (const auto k_StAfter = QueryFileStat(file); k_StAfter && *stBefore == *k_StAfter &&
                                                        k_StAfter->m_Size == k_Streamed->m_Size &&
                                                        StatIsClean(*k_StAfter, WallNowNs()))
        {
            if (key.empty())
            {
                key = ProbePathBytes(file.lexically_normal());
            }
            if (!key.empty() && key.find('\n') == std::string::npos)
            {
                const std::unique_lock<std::shared_mutex> k_Lock(m_Mu);
                const auto k_Existing = m_Entries.find(key);
                if (k_Existing != m_Entries.end())
                {
                    k_Existing->second.m_Stat = *k_StAfter;
                    k_Existing->second.m_Blake3Digest = k_RawDigest;
                    k_Existing->second.m_ProductDigest = k_ProdDigest;
                    m_Dirty = true;
                }
                else if (m_Entries.size() < k_StatIndexEntryLimit)
                {
                    m_Entries.emplace(key, StatIndexEntry{key, *k_StAfter, k_RawDigest, k_ProdDigest});
                    m_Dirty = true;
                }
            }
        }
    }
    return DualResult{k_Streamed->m_Size, k_RawDigest, k_ProdDigest};
}

auto StatIndex::ProductDigestOf(const Fs::path& file, uint64_t limit, bool* hit, uint64_t* streamed)
    -> std::optional<FileDigest>
{
    const auto k_Got = Resolve(file, limit, hit, streamed);
    if (!k_Got)
    {
        return std::nullopt;
    }
    return FileDigest{k_Got->m_Product, k_Got->m_Size};
}

auto StatIndex::CachedProductDigest(const Fs::path& file, uint64_t limit,
                                    std::optional<FileStatMeta>* observedStat) const -> std::optional<FileDigest>
{
    if (observedStat)
    {
        observedStat->reset();
    }
    if (m_Bypass)
    {
        return std::nullopt;
    }
    const auto k_St = QueryFileStat(file);
    if (observedStat)
    {
        *observedStat = k_St;
    }
    if (!k_St || k_St->m_Size > limit || !StatIsClean(*k_St, WallNowNs()))
    {
        return std::nullopt;
    }
    const std::string k_Key = ProbePathBytes(file.lexically_normal());
    const std::shared_lock<std::shared_mutex> k_Lock(m_Mu);
    const auto k_Found = m_Entries.find(k_Key);
    if (k_Found == m_Entries.end() || !(k_Found->second.m_Stat == *k_St))
    {
        return std::nullopt;
    }
    return FileDigest{k_Found->second.m_ProductDigest, k_St->m_Size};
}

void StatIndex::SeedIfClean(const Fs::path& file, const std::optional<FileStatMeta>& stBefore, std::string_view bytes,
                            const Digest& productDigest)
{
    if (m_Bypass || !stBefore || stBefore->m_Size != bytes.size())
    {
        return;
    }
    const auto k_StAfter = QueryFileStat(file);
    if (!k_StAfter || !(*stBefore == *k_StAfter) || k_StAfter->m_Size != bytes.size() ||
        !StatIsClean(*k_StAfter, WallNowNs()))
    {
        return;
    }
    const std::string k_Key = ProbePathBytes(file.lexically_normal());
    if (k_Key.empty() || k_Key.find('\n') != std::string::npos)
    {
        return;
    }
    Hasher raw;
    raw.Update(bytes);
    const Digest k_RawDigest = raw.GetDigest();
    const std::unique_lock<std::shared_mutex> k_Lock(m_Mu);
    const auto k_Existing = m_Entries.find(k_Key);
    if (k_Existing != m_Entries.end())
    {
        k_Existing->second.m_Stat = *k_StAfter;
        k_Existing->second.m_Blake3Digest = k_RawDigest;
        k_Existing->second.m_ProductDigest = productDigest;
        m_Dirty = true;
    }
    else if (m_Entries.size() < k_StatIndexEntryLimit)
    {
        m_Entries.emplace(k_Key, StatIndexEntry{k_Key, *k_StAfter, k_RawDigest, productDigest});
        m_Dirty = true;
    }
}

auto StatIndex::RawFingerprintOf(const Fs::path& file, uint64_t limit, bool* hit) -> std::optional<std::string>
{
    const auto k_Got = Resolve(file, limit, hit);
    if (!k_Got)
    {
        return std::nullopt;
    }
    return ToHex(k_Got->m_Raw);
}

void StatIndex::Save() const
{
    if (m_Bypass || m_File.empty())
    {
        return;
    }
    std::vector<StatIndexEntry> snapshot;
    {
        const std::shared_lock<std::shared_mutex> k_Lock(m_Mu);
        if (!m_Dirty || m_Entries.empty())
        {
            return;
        }
        snapshot.reserve(m_Entries.size());
        for (const auto& [k_Unused, k_Entry] : m_Entries)
        {
            snapshot.push_back(k_Entry);
        }
    }
    std::sort(snapshot.begin(), snapshot.end(),
              [](const StatIndexEntry& a, const StatIndexEntry& b)
              {
                  return a.m_Path < b.m_Path;
              });
    // Trim from the end if the serialized form exceeds stat_index_max_bytes.
    std::optional<std::string> formatted = FormatStatIndex(m_Secret, snapshot);
    while (!formatted && !snapshot.empty())
    {
        snapshot.resize(snapshot.size() * 3 / 4);
        formatted = FormatStatIndex(m_Secret, snapshot);
    }
    if (!formatted)
    {
        return;
    }
    std::error_code ec;
    Fs::create_directories(m_File.parent_path(), ec);
    if (ec)
    {
        return;
    }
    // Concurrent-writer-safe atomic publish via unique per-process/counter
    // temp file (never a shared `.staged` name that races across parallel
    // builds).
    static std::atomic<uint64_t> saveSeq{0};
#ifdef _WIN32
    const auto k_Pid = static_cast<unsigned long long>(_getpid());
#else
    const auto k_Pid = static_cast<unsigned long long>(::getpid());
#endif
    const Fs::path k_Staged = m_File.parent_path() / ("." + m_File.filename().string() + ".tmp-" +
                                                      std::to_string(k_Pid) + "-" + std::to_string(++saveSeq));
    if (!TryStageFile(k_Staged, *formatted, m_File))
    {
        return;
    }
    bool published = false;
    for (int attempt = 0;; ++attempt)
    {
        Fs::rename(k_Staged, m_File, ec);
        if (!ec)
        {
            published = true;
            break;
        }
        if (attempt == 5)
        {
            break;
        }
#ifdef _WIN32
        std::this_thread::sleep_for(std::chrono::milliseconds(4));
#else
        break;
#endif
    }
    if (!published)
    {
        if (TryPublishFile(k_Staged, m_File))
        {
            published = true;
        }
        else
        {
            std::error_code ignored;
            Fs::remove(k_Staged, ignored);
        }
    }
    if (published)
    {
        const std::shared_lock<std::shared_mutex> k_Lock(m_Mu);
        DaemonStoreStatIndex(m_File, m_Secret, m_Entries);
    }
}

auto StatIndex::Size() const -> size_t
{
    const std::shared_lock<std::shared_mutex> k_Lock(m_Mu);
    return m_Entries.size();
}

} // namespace Agni
