#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <system_error>
#include <vector>

#include "base/Digest.hpp"
#include "base/Hash.hpp"
#include "cache/Products.hpp"
#include "cache/StdlibCache.hpp"
#include "cache/StdlibFiles.hpp"
#include "cache/StdlibFormat.hpp"
#include "platform/Files.hpp"

namespace Agni
{

namespace Fs = std::filesystem;

using StdlibInternal::AtomicPublishBestEffort;
using StdlibInternal::HashRegularFile;
using StdlibInternal::StreamRegularFile;
using StdlibInternal::TouchMtimeBestEffort;
using StdlibInternal::UniqueTempSuffix;
using StdlibInternal::WriteAndPublishBestEffort;

auto StdlibCache::MaterializeObject(const Digest& cguKey, const Fs::path& localDest, uint64_t* bytesStreamed) const
    -> std::optional<FileDigest>
{
    if (!m_Enabled)
    {
        return std::nullopt;
    }
    const std::string k_Hex = ToHex(ObjectKey(m_Secret, cguKey));
    const Fs::path k_Shard = Fs::path("obj") / k_Hex.substr(0, 2);
    if (!CheckDirSafe(k_Shard))
    {
        return std::nullopt;
    }
    const Fs::path k_MetaFile = m_Root / k_Shard / (k_Hex + ".sha");
    const Fs::path k_ObjFile = m_Root / k_Shard / (k_Hex + ".obj");
    std::error_code ec;
    if (!Fs::is_regular_file(Fs::symlink_status(k_MetaFile, ec)) || ec)
    {
        return std::nullopt;
    }
    const auto k_MetaRead = ReadBounded(k_MetaFile, k_StdCacheMaxMetaBytes);
    if (k_MetaRead.m_Status != BoundedRead::Status::Ok)
    {
        return std::nullopt;
    }
    const auto k_Meta = ParseStdObjectMeta(m_Secret, k_MetaRead.m_Text);
    if (!k_Meta)
    {
        return std::nullopt;
    }
    // Single-pass verified stream-copy into a unique staged file in
    // `local_dest.parent_path()`, eliminating both shared-inode hardlink
    // hazards across trust boundaries and any verify-then-copy TOCTOU.
    if (!Fs::exists(localDest.parent_path(), ec))
    {
        ec.clear();
        Fs::create_directories(localDest.parent_path(), ec);
        if (ec)
        {
            return std::nullopt;
        }
    }
    const Fs::path k_Staged =
        localDest.parent_path() / ("." + localDest.filename().string() + ".std-" + UniqueTempSuffix());
    const auto k_Hashed = StreamRegularFile(k_ObjFile, k_Meta->m_Size, &m_Secret, &k_Staged, bytesStreamed);
    if (!k_Hashed || k_Hashed->m_Size != k_Meta->m_Size || !DigestEqual(k_Hashed->m_Raw, k_Meta->m_Blake3))
    {
        Fs::remove(k_Staged, ec);
        return std::nullopt;
    }
    if (!AtomicPublishBestEffort(k_Staged, localDest))
    {
        // Concurrent writer may have already published the exact same content at
        // `local_dest`.
        const auto k_Existing = StreamRegularFile(localDest, k_Meta->m_Size, &m_Secret, nullptr, bytesStreamed);
        if (!k_Existing || k_Existing->m_Size != k_Meta->m_Size || !DigestEqual(k_Existing->m_Raw, k_Meta->m_Blake3))
        {
            return std::nullopt;
        }
    }
    // Touch only `.sha` (1 syscall instead of 2): LRU group age uses max(mtime)
    // across files.
    TouchMtimeBestEffort(k_MetaFile);
    return FileDigest{k_Hashed->m_Product, k_Meta->m_Size};
}

void StdlibCache::PublishObject(const Digest& cguKey, const Fs::path& localObject, uint64_t expectedSize) const
{
    if (!m_Enabled || expectedSize > k_StdCacheMaxObjBytes)
    {
        return;
    }
    const std::string k_Hex = ToHex(ObjectKey(m_Secret, cguKey));
    const Fs::path k_Shard = Fs::path("obj") / k_Hex.substr(0, 2);
    if (!CheckDirSafe(k_Shard))
    {
        return;
    }
    const Fs::path k_Dir = m_Root / k_Shard;
    const Fs::path k_ObjFile = k_Dir / (k_Hex + ".obj");
    const Fs::path k_MetaFile = k_Dir / (k_Hex + ".sha");
    // Skip redundant write only if an existing entry is valid AND its .obj
    // bytes hash to meta->blake3 (so a same-size corrupted .obj self-heals on
    // rebuild!).
    std::error_code ec;
    if (Fs::is_regular_file(Fs::symlink_status(k_MetaFile, ec)) && !ec &&
        Fs::is_regular_file(Fs::symlink_status(k_ObjFile, ec)) && !ec && Fs::file_size(k_ObjFile, ec) == expectedSize &&
        !ec)
    {
        const auto k_MetaRead = ReadBounded(k_MetaFile, k_StdCacheMaxMetaBytes);
        if (k_MetaRead.m_Status == BoundedRead::Status::Ok)
        {
            if (const auto k_Meta = ParseStdObjectMeta(m_Secret, k_MetaRead.m_Text);
                k_Meta && k_Meta->m_Size == expectedSize)
            {
                const auto k_Existing = HashRegularFile(k_ObjFile, expectedSize, nullptr);
                if (k_Existing && k_Existing->m_Size == expectedSize &&
                    DigestEqual(k_Existing->m_Raw, k_Meta->m_Blake3))
                {
                    return;
                }
            }
        }
    }
    Fs::create_directories(k_Dir, ec);
    if (ec)
    {
        return;
    }
    const Fs::path k_StagedObj = k_Dir / ("." + k_Hex + ".obj.tmp-" + UniqueTempSuffix());
    const auto k_Hashed = StreamRegularFile(localObject, expectedSize, nullptr, &k_StagedObj);
    if (!k_Hashed || k_Hashed->m_Size != expectedSize)
    {
        Fs::remove(k_StagedObj, ec);
        return;
    }
    if (!AtomicPublishBestEffort(k_StagedObj, k_ObjFile))
    {
        return;
    }
    const std::string k_MetaText = FormatStdObjectMeta(m_Secret, StdObjectMeta{expectedSize, k_Hashed->m_Raw});
    if (WriteAndPublishBestEffort(k_MetaFile, k_MetaText))
    {
        const uint64_t k_Budget = ResolveStdlibCacheMaxBytes();
        if (k_Budget > 0)
        {
            const uint64_t k_Threshold =
                std::min<uint64_t>(std::max<uint64_t>(k_Budget / 4, uint64_t{64} << 10U), uint64_t{4} << 20U);
            const uint64_t k_Prev = m_WrittenBytes.fetch_add(expectedSize, std::memory_order_relaxed);
            const uint64_t k_Acc = k_Prev + expectedSize;
            if (k_Prev == 0 || k_Acc >= k_Threshold)
            {
                // Store 1 (not 0) on reset or zero-byte first write so the next write
                // does not re-arm the initial-write branch and double-call MaybeTrim().
                if (k_Acc >= k_Threshold || k_Acc == 0)
                {
                    m_WrittenBytes.store(1, std::memory_order_relaxed);
                }
                MaybeTrim();
            }
        }
    }
}

auto StdlibCache::GetCallees(const Digest& baseKey) const -> std::optional<std::vector<std::string>>
{
    if (!m_Enabled)
    {
        return std::nullopt;
    }
    const std::string k_Hex = ToHex(ObjectKey(m_Secret, baseKey));
    const Fs::path k_Shard = Fs::path("copy") / k_Hex.substr(0, 2);
    if (!CheckDirSafe(k_Shard))
    {
        return std::nullopt;
    }
    const Fs::path k_File = m_Root / k_Shard / (k_Hex + ".callees");
    std::error_code ec;
    if (!Fs::is_regular_file(Fs::symlink_status(k_File, ec)) || ec)
    {
        return std::nullopt;
    }
    const auto k_Read = ReadBounded(k_File, k_StdCacheMaxCalleesBytes);
    if (k_Read.m_Status != BoundedRead::Status::Ok)
    {
        return std::nullopt;
    }
    auto parsed = ParseStdCallees(m_Secret, k_Read.m_Text, k_StdCacheMaxCalleesBytes);
    if (parsed)
    {
        TouchMtimeBestEffort(k_File);
    }
    return parsed;
}

void StdlibCache::PublishCallees(const Digest& baseKey, const std::vector<std::string>& callees) const
{
    if (!m_Enabled)
    {
        return;
    }
    for (size_t i = 0; i < callees.size(); ++i)
    {
        if (callees[i].empty() || callees[i].find('\n') != std::string::npos ||
            (i > 0 && !(callees[i - 1] < callees[i])))
        {
            return;
        }
    }
    const std::string k_Text = FormatStdCallees(m_Secret, callees);
    if (k_Text.size() > k_StdCacheMaxCalleesBytes)
    {
        return;
    }
    const std::string k_Hex = ToHex(ObjectKey(m_Secret, baseKey));
    const Fs::path k_Shard = Fs::path("copy") / k_Hex.substr(0, 2);
    if (!CheckDirSafe(k_Shard))
    {
        return;
    }
    const Fs::path k_File = m_Root / k_Shard / (k_Hex + ".callees");
    std::error_code ec;
    if (Fs::is_regular_file(Fs::symlink_status(k_File, ec)) && !ec)
    {
        const auto k_Existing = ReadBounded(k_File, k_Text.size() + 1);
        if (k_Existing.m_Status == BoundedRead::Status::Ok && k_Existing.m_Text == k_Text)
        {
            return;
        }
    }
    (void)WriteAndPublishBestEffort(k_File, k_Text);
}

} // namespace Agni
