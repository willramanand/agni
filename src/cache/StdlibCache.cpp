#include "cache/StdlibCache.hpp"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "base/Digest.hpp"
#include "base/Hash.hpp"
#include "cache/DigestBytes.hpp"
#include "cache/snapshot/Format.hpp"
#include "cache/snapshot/SnapshotStore.hpp"
#include "cache/StdlibCount.hpp"
#include "cache/StdlibFiles.hpp"
#include "cache/StdlibSummaries.hpp"
#include "cache/SummaryFormat.hpp"
#include "cache/SummaryReach.hpp"
#include "daemon/MetadataCache.hpp"
#include "model/BodySummary.hpp"
#include "model/Program.hpp"
#include "partition/Reachability.hpp"
#include "platform/Environment.hpp"
#include "platform/Files.hpp"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h> // IWYU pragma: keep

#include <cstdlib>
#include <memory>
#else
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace Agni
{
namespace Fs = std::filesystem;

using CacheInternal::DigestBytes;
using CacheInternal::ParseU64;
using StdlibInternal::ReadRegularFileBounded;
using StdlibInternal::TouchMtimeBestEffort;
using StdlibInternal::WriteAndPublishBestEffort;

namespace
{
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

auto EnvPath(const char* name) -> std::optional<Fs::path>
{
#ifdef _WIN32
    const std::wstring k_Wide(name, name + std::strlen(name));
    wchar_t* value = nullptr;
    size_t size = 0;
    if (_wdupenv_s(&value, &size, k_Wide.c_str()) != 0)
    {
        return std::nullopt;
    }
    const std::unique_ptr<wchar_t, decltype(&std::free)> k_Storage(value, &std::free);
    return value && *value ? std::optional<Fs::path>(Fs::path(value)) : std::nullopt;
#else
    const auto k_Value = TryEnvironmentValue(name);
    return k_Value && *k_Value && !(*k_Value)->empty() ? std::optional<Fs::path>(Fs::path(**k_Value)) : std::nullopt;
#endif
}

auto FormatReachMap(const Digest& secret, const SummaryReachMap& map) -> std::string
{
    std::vector<std::string> unitKeys;
    unitKeys.reserve(map.m_Units.size());
    for (const auto& [k_K, k_Unused] : map.m_Units)
    {
        if (k_K.size() == k_HashSize)
        {
            unitKeys.push_back(k_K);
        }
    }
    std::sort(unitKeys.begin(), unitKeys.end());
    std::string body;
    for (const auto& k : unitKeys)
    {
        Digest pred{};
        std::memcpy(pred.data(), k.data(), k_HashSize);
        const auto& fnMap = map.m_Units.at(k);
        std::vector<const SummaryFunctionReach*> entries;
        entries.reserve(fnMap.size());
        for (const auto& [k_Unused, k_FnReach] : fnMap)
        {
            entries.push_back(&k_FnReach);
        }
        std::sort(entries.begin(), entries.end(),
                  [](const SummaryFunctionReach* a, const SummaryFunctionReach* b)
                  {
                      return a->m_LinkName < b->m_LinkName;
                  });
        body += "unit " + ToHex(pred) + ' ' + std::to_string(entries.size()) + '\n';
        for (const auto* e : entries)
        {
            body += "fn " + std::to_string(e->m_LinkName.size()) + ':' + e->m_LinkName + ' ' +
                    std::to_string(e->m_Callees.size()) + ' ' + std::to_string(e->m_NominalTypes.size()) + '\n';
            for (const auto& c : e->m_Callees)
            {
                body += "c " + std::to_string(c.size()) + ':' + c + '\n';
            }
            for (const auto& t : e->m_NominalTypes)
            {
                body += "t " + std::to_string(t.size()) + ':' + t + '\n';
            }
        }
    }
    Hasher h(secret);
    h.Update("agni-summary-reach-mac-1\n").Update(body);
    return std::string("agni-summary-reach-1\nmac ") + ToHex(h.GetDigest()) + '\n' + body;
}

// Best-effort cross-process exclusive advisory lock file (non-blocking or short
// bounded retry).
class StdCacheLock
{
public:
    StdCacheLock(const Fs::path& lockFile, unsigned retryMs)
    {
        std::error_code ec;
        if (lockFile.has_parent_path())
        {
            Fs::create_directories(lockFile.parent_path(), ec);
            if (ec)
            {
                return;
            }
        }
#ifdef _WIN32
        m_Handle = CreateFileW(lockFile.c_str(), GENERIC_READ | GENERIC_WRITE,
                               FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_ALWAYS,
                               FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        if (m_Handle == INVALID_HANDLE_VALUE)
        {
            return;
        }
        FILE_ATTRIBUTE_TAG_INFO tag{};
        if (!GetFileInformationByHandleEx(m_Handle, FileAttributeTagInfo, &tag, sizeof tag) ||
            (tag.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0 ||
            ((tag.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0 && IsReparseTagNameSurrogate(tag.ReparseTag)))
        {
            CloseHandle(m_Handle);
            m_Handle = INVALID_HANDLE_VALUE;
            return;
        }
        const auto k_Deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(retryMs);
        for (;;)
        {
            OVERLAPPED ov{};
            if (LockFileEx(m_Handle, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, 1, 0, &ov))
            {
                m_Locked = true;
                return;
            }
            if (retryMs == 0 || std::chrono::steady_clock::now() >= k_Deadline)
            {
                CloseHandle(m_Handle);
                m_Handle = INVALID_HANDLE_VALUE;
                return;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
#else
        m_Fd = ::open(lockFile.c_str(), O_CREAT | O_RDWR | O_NOFOLLOW | O_CLOEXEC, 0600);
        if (m_Fd < 0)
        {
            return;
        }
        struct stat st{};
        if (::fstat(m_Fd, &st) != 0 || !S_ISREG(st.st_mode))
        {
            ::close(m_Fd);
            m_Fd = -1;
            return;
        }
        const auto k_Deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(retryMs);
        for (;;)
        {
            if (::flock(m_Fd, LOCK_EX | LOCK_NB) == 0)
            {
                m_Locked = true;
                return;
            }
            if (retryMs == 0 || std::chrono::steady_clock::now() >= k_Deadline)
            {
                ::close(m_Fd);
                m_Fd = -1;
                return;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
#endif
    }
    StdCacheLock(const StdCacheLock&) = delete;
    auto operator=(const StdCacheLock&) -> StdCacheLock& = delete;
    ~StdCacheLock()
    {
#ifdef _WIN32
        if (m_Handle != INVALID_HANDLE_VALUE)
        {
            if (m_Locked)
            {
                OVERLAPPED ov{};
                UnlockFileEx(m_Handle, 0, 1, 0, &ov);
            }
            CloseHandle(m_Handle);
        }
#else
        if (m_Fd >= 0)
        {
            if (m_Locked)
            {
                (void)::flock(m_Fd, LOCK_UN);
            }
            ::close(m_Fd);
        }
#endif
    }
    [[nodiscard]]
    auto Locked() const -> bool
    {
        return m_Locked;
    }

private:
#ifdef _WIN32
    HANDLE m_Handle = INVALID_HANDLE_VALUE;
#else
    int m_Fd = -1;
#endif
    bool m_Locked = false;
};
} // namespace

auto ResolveStdlibCacheMaxBytes() -> uint64_t
{
    if (const auto k_Raw = TryAgniEnv("STD_CACHE_MAX_MIB"); k_Raw && *k_Raw && !(*k_Raw)->empty())
    {
        if (**k_Raw == "0")
        {
            return 0;
        }
        if (const auto k_Mib = ParseU64(**k_Raw, uint64_t{1} << 20U); k_Mib && *k_Mib > 0)
        {
            return *k_Mib << 20U;
        }
    }
    return k_StdCacheDefaultMaxBytes;
}

auto ResolveStdlibCacheDir(bool noIncremental, bool verifyIncremental) -> std::optional<Fs::path>
{
    const auto k_VerifyEnv = TryEnvironmentValue("AGNI_INTERNAL_VERIFY_INCREMENTAL");
    if (noIncremental || verifyIncremental || (k_VerifyEnv && *k_VerifyEnv == "1"))
    {
        return std::nullopt;
    }
    if (const auto k_Raw = TryAgniEnv("STD_CACHE"); k_Raw && *k_Raw && !(*k_Raw)->empty())
    {
        if (AsciiIequals(**k_Raw, "off") || **k_Raw == "0" || AsciiIequals(**k_Raw, "false"))
        {
            return std::nullopt;
        }
        // Prefer wide path on Windows for non-ASCII paths.
        const auto k_Configured = EnvPath("AGNI_STD_CACHE");
        const Fs::path k_Chosen = k_Configured ? *k_Configured : Fs::path(**k_Raw);
        std::error_code ec;
        const auto k_Abs = Fs::absolute(k_Chosen, ec);
        if (ec || k_Abs.empty())
        {
            return std::nullopt;
        }
        return k_Abs.lexically_normal();
    }
#ifdef _WIN32
    if (const auto k_Local = EnvPath("LOCALAPPDATA"); k_Local && k_Local->is_absolute())
    {
        return (*k_Local / "agni" / "std-cache").lexically_normal();
    }
    return std::nullopt;
#else
    if (const auto k_Xdg = EnvPath("XDG_CACHE_HOME"); k_Xdg && k_Xdg->is_absolute())
    {
        return (*k_Xdg / "agni" / "std-cache").lexically_normal();
    }
    if (const auto k_Home = EnvPath("HOME"); k_Home && k_Home->is_absolute())
    {
        return (*k_Home / ".cache" / "agni" / "std-cache").lexically_normal();
    }
    return std::nullopt;
#endif
}

StdlibCache::StdlibCache(std::optional<Fs::path> root, const Digest& secret) : m_Secret(secret)
{
    if (!root || root->empty())
    {
        return;
    }
    m_Root = root->lexically_normal();
    if (!m_Root.has_filename() && m_Root.has_relative_path())
    {
        m_Root = m_Root.parent_path();
    }
    m_Enabled = !m_Root.empty();
}

auto StdlibCache::ObjectKey(const Digest& secret, const Digest& cguKey) -> Digest
{
    Hasher h(secret);
    h.Update("agni-std-obj-key-1\n").Update(cguKey.data(), cguKey.size());
    return h.GetDigest();
}

auto StdlibCache::SummaryContextKey(const Digest& secret, std::string_view stdContext) -> Digest
{
    Hasher h(secret);
    h.Update("agni-std-summary-ctx-1\n").Update(stdContext);
    return h.GetDigest();
}

auto StdlibCache::CheckDirSafe(const Fs::path& leaf) const -> bool
{
    if (!m_Enabled)
    {
        return false;
    }
    if (m_Root.is_relative())
    {
        return TryRequireNoLinks({}, m_Root / leaf, "stdlib cache").has_value();
    }
    if (m_Root.has_relative_path())
    {
        return TryRequireNoLinks(m_Root.parent_path(), m_Root.filename() / leaf, "stdlib cache").has_value();
    }
    return TryRequireNoLinks(m_Root, leaf, "stdlib cache").has_value();
}

auto StdlibCache::ObjectPath(const Digest& cguKey) const -> Fs::path
{
    const std::string k_Hex = ToHex(ObjectKey(m_Secret, cguKey));
    return m_Root / "obj" / k_Hex.substr(0, 2) / (k_Hex + ".obj");
}

auto StdlibCache::ObjectMetaPath(const Digest& cguKey) const -> Fs::path
{
    const std::string k_Hex = ToHex(ObjectKey(m_Secret, cguKey));
    return m_Root / "obj" / k_Hex.substr(0, 2) / (k_Hex + ".sha");
}

auto StdlibCache::CalleesPath(const Digest& baseKey) const -> Fs::path
{
    const std::string k_Hex = ToHex(ObjectKey(m_Secret, baseKey));
    return m_Root / "copy" / k_Hex.substr(0, 2) / (k_Hex + ".callees");
}

auto StdlibCache::SummaryPath(const Digest& ctxKey) const -> Fs::path
{
    return m_Root / "summary" / (ToHex(ctxKey) + ".sum");
}

auto StdlibCache::ReachPath(const Digest& ctxKey) const -> Fs::path
{
    return m_Root / "summary" / (ToHex(ctxKey) + ".reach");
}

auto StdlibCache::SnapshotPath(const Digest& ctxKey) const -> Fs::path
{
    return m_Root / "snapshot" / (ToHex(ctxKey) + ".agnimod");
}

auto StdlibCache::LoadSummaries(const Digest& ctxKey) const -> std::optional<SummaryFile>
{
    if (!m_Enabled)
    {
        return std::nullopt;
    }
    if (!CheckDirSafe("summary"))
    {
        return std::nullopt;
    }
    const Fs::path k_File = SummaryPath(ctxKey);
    if (auto cached = DaemonLookupSummaryFile(k_File, m_Secret))
    {
        return cached;
    }
    std::error_code ec;
    if (!Fs::is_regular_file(Fs::symlink_status(k_File, ec)) || ec)
    {
        return std::nullopt;
    }
    const auto k_Read = ReadBounded(k_File, k_StdCacheMaxSummaryBytes);
    if (k_Read.m_Status != BoundedRead::Status::Ok)
    {
        return std::nullopt;
    }
    auto parsed = ParseSummaries(m_Secret, k_Read.m_Text, k_StdCacheMaxSummaryBytes);
    if (parsed)
    {
        TouchMtimeBestEffort(k_File);
        DaemonStoreSummaryFile(k_File, m_Secret, *parsed);
    }
    return parsed;
}

auto StdlibCache::LoadReach(const Digest& ctxKey) const -> std::optional<SummaryReachMap>
{
    if (!m_Enabled)
    {
        return std::nullopt;
    }
    if (!CheckDirSafe("summary"))
    {
        return std::nullopt;
    }
    const Fs::path k_File = ReachPath(ctxKey);
    if (auto cached = DaemonLookupSummaryReach(k_File, m_Secret))
    {
        return cached;
    }
    std::error_code ec;
    if (!Fs::is_regular_file(Fs::symlink_status(k_File, ec)) || ec)
    {
        return std::nullopt;
    }
    const auto k_Read = ReadBounded(k_File, k_StdCacheMaxSummaryBytes);
    if (k_Read.m_Status != BoundedRead::Status::Ok)
    {
        return std::nullopt;
    }
    auto parsed = ParseSummaryReach(m_Secret, k_Read.m_Text, k_StdCacheMaxSummaryBytes);
    if (parsed)
    {
        TouchMtimeBestEffort(k_File);
        DaemonStoreSummaryReach(k_File, m_Secret, *parsed);
    }
    return parsed;
}

void StdlibCache::PublishSummaries(const Digest& ctxKey, const SummaryFile& freshStdUnits,
                                   const SummaryReachMap& freshStdReach) const
{
    if (!m_Enabled || freshStdUnits.m_Units.empty())
    {
        return;
    }
    if (!CheckDirSafe("summary"))
    {
        return;
    }
    bool updated = false;
    {
        // Serialize concurrent load-merge-write across parallel `tests/*.agni`
        // builds so they never drop each other's newly published stdlib unit
        // summaries.
        const StdCacheLock k_MergeLock(m_Root / "summary" / "merge.lock", 250);
        if (!k_MergeLock.Locked())
        {
            return;
        }
        SummaryFile merged;
        std::unordered_set<std::string> seenPredict;
        std::unordered_set<std::string> seenSource;
        for (const auto& u : freshStdUnits.m_Units)
        {
            if (merged.m_Units.size() >= k_StdCacheMaxSummaryUnits)
            {
                break;
            }
            const std::string k_P = DigestBytes(u.m_Predict);
            const std::string k_S = DigestBytes(u.m_Source);
            if (seenPredict.insert(k_P).second && seenSource.insert(k_S).second)
            {
                merged.m_Units.push_back(u);
            }
        }
        if (auto existing = LoadSummaries(ctxKey))
        {
            for (const auto& u : existing->m_Units)
            {
                if (merged.m_Units.size() >= k_StdCacheMaxSummaryUnits)
                {
                    break;
                }
                const std::string k_P = DigestBytes(u.m_Predict);
                const std::string k_S = DigestBytes(u.m_Source);
                if (!seenPredict.contains(k_P) && !seenSource.contains(k_S))
                {
                    seenPredict.insert(k_P);
                    seenSource.insert(k_S);
                    merged.m_Units.push_back(u);
                }
            }
        }
        std::sort(merged.m_Units.begin(), merged.m_Units.end(),
                  [](const UnitSummary& a, const UnitSummary& b)
                  {
                      return a.m_Predict < b.m_Predict;
                  });

        SummaryReachMap mergedReach;
        if (auto existingReach = LoadReach(ctxKey))
        {
            for (auto& [k_K, v] : existingReach->m_Units)
            {
                if (seenPredict.contains(k_K))
                {
                    mergedReach.m_Units.emplace(k_K, std::move(v));
                }
            }
        }
        for (const auto& [k_K, k_V] : freshStdReach.m_Units)
        {
            if (seenPredict.contains(k_K))
            {
                mergedReach.m_Units[k_K] = k_V;
            }
        }

        const std::string k_SumText = FormatSummaries(m_Secret, merged);
        const std::string k_ReachText = FormatReachMap(m_Secret, mergedReach);
        if (k_SumText.size() > k_StdCacheMaxSummaryBytes || k_ReachText.size() > k_StdCacheMaxSummaryBytes)
        {
            return;
        }
        // Write reach before summary so a reader seeing a summary always finds
        // its reach entries.
        const Fs::path k_Rpath = ReachPath(ctxKey);
        std::error_code ec;
        const bool k_ReachExisted = Fs::is_regular_file(Fs::symlink_status(k_Rpath, ec)) && !ec;
        bool reachSame = false;
        std::optional<std::string> priorReach;
        if (k_ReachExisted)
        {
            const auto k_CurReach = ReadBounded(k_Rpath, k_StdCacheMaxSummaryBytes);
            if (k_CurReach.m_Status == BoundedRead::Status::Ok)
            {
                reachSame = k_CurReach.m_Text == k_ReachText;
                if (!reachSame)
                {
                    priorReach = k_CurReach.m_Text;
                }
            }
        }
        bool reachOk = reachSame;
        if (!reachSame)
        {
            reachOk = WriteAndPublishBestEffort(k_Rpath, k_ReachText);
            if (!reachOk)
            {
                return;
            }
            updated = true;
        }
        const Fs::path k_Spath = SummaryPath(ctxKey);
        ec.clear();
        bool sumSame = false;
        if (Fs::is_regular_file(Fs::symlink_status(k_Spath, ec)) && !ec)
        {
            const auto k_CurSum = ReadBounded(k_Spath, k_SumText.size() + 1);
            sumSame = k_CurSum.m_Status == BoundedRead::Status::Ok && k_CurSum.m_Text == k_SumText;
        }
        bool sumOk = sumSame;
        if (!sumSame)
        {
            sumOk = WriteAndPublishBestEffort(k_Spath, k_SumText);
            if (!sumOk)
            {
                if (!reachSame)
                {
                    if (priorReach)
                    {
                        (void)WriteAndPublishBestEffort(k_Rpath, *priorReach);
                    }
                    else if (!k_ReachExisted)
                    {
                        ec.clear();
                        Fs::remove(k_Rpath, ec);
                    }
                }
                return;
            }
            updated = true;
        }
        if (reachOk && sumOk)
        {
            DaemonStoreSummaryReach(k_Rpath, m_Secret, mergedReach);
            DaemonStoreSummaryFile(k_Spath, m_Secret, merged);
        }
    }
    // Run GC trim outside `merge_lock` so sibling processes' summary merges do
    // not stall on a cache directory scan.
    if (updated)
    {
        MaybeTrim();
    }
}

auto StdlibCache::LoadSnapshot(const Digest& ctxKey, const Digest& expectedContextDigest) const
    -> std::optional<StdSnapshot>
{
    if (!m_Enabled)
    {
        return std::nullopt;
    }
    if (!CheckDirSafe("snapshot"))
    {
        return std::nullopt;
    }
    const Fs::path k_File = SnapshotPath(ctxKey);
    auto bytes = ReadRegularFileBounded(k_File, k_StdSnapshotMaxBytes);
    if (!bytes)
    {
        return std::nullopt;
    }
    auto parsed = ParseStdSnapshot(m_Secret, expectedContextDigest, std::move(*bytes), k_StdSnapshotMaxBytes);
    if (parsed)
    {
        TouchMtimeBestEffort(k_File);
    }
    return parsed;
}

void StdlibCache::PublishSnapshot(const Digest& ctxKey, const Digest& contextDigest, const Program& program,
                                  const Fs::path& stdRoot) const
{
    if (!m_Enabled)
    {
        return;
    }
    if (!CheckDirSafe("snapshot"))
    {
        return;
    }
    bool updated = false;
    {
        const StdCacheLock k_MergeLock(m_Root / "snapshot" / "merge.lock", 250);
        if (!k_MergeLock.Locked())
        {
            return;
        }
        const auto k_Existing = LoadSnapshot(ctxKey, contextDigest);
        const auto k_Encoded =
            SerializeStdSnapshot(m_Secret, contextDigest, program, stdRoot, k_Existing ? &*k_Existing : nullptr);
        if (!k_Encoded || k_Encoded->size() > k_StdSnapshotMaxBytes)
        {
            return;
        }
        const Fs::path k_Spath = SnapshotPath(ctxKey);
        updated = WriteAndPublishBestEffort(k_Spath, *k_Encoded);
    }
    if (updated)
    {
        MaybeTrim();
    }
}

void StdlibCache::TrimToBudget(uint64_t maxBytes) const
{
    if (!m_Enabled || maxBytes == 0)
    {
        return;
    }
    TrimImpl(maxBytes, 250);
}

void StdlibCache::MaybeTrim() const
{
    const uint64_t k_Budget = ResolveStdlibCacheMaxBytes();
    if (!m_Enabled || k_Budget == 0)
    {
        return;
    }
    // Throttle automatic trims to at most once per 60s under production budgets
    // (>= 16 MiB) so normal builds pay zero directory-scan cost; small explicit
    // test budgets trim right away.
    if (k_Budget >= (uint64_t{16} << 20U))
    {
        std::error_code ec;
        const Fs::path k_Stamp = m_Root / "gc.stamp";
        if (Fs::is_regular_file(Fs::symlink_status(k_Stamp, ec)) && !ec)
        {
            const auto k_Mt = Fs::last_write_time(k_Stamp, ec);
            if (!ec)
            {
                const auto k_Now = Fs::file_time_type::clock::now();
                if (k_Mt > k_Now)
                {
                    // Clock stepped backward: reset future stamp instead of scanning
                    // every call.
                    TouchMtimeBestEffort(k_Stamp);
                    return;
                }
                if (k_Now - k_Mt < std::chrono::seconds(60))
                {
                    return;
                }
            }
        }
    }
    TrimImpl(k_Budget, 0);
}

void StdlibCache::TrimImpl(uint64_t maxBytes, unsigned lockWaitMs) const
{
    if (!m_Enabled || maxBytes == 0)
    {
        return;
    }
    if (!CheckDirSafe("obj") || !CheckDirSafe("copy") || !CheckDirSafe("summary") || !CheckDirSafe("snapshot"))
    {
        return;
    }
    const StdCacheLock k_GcLock(m_Root / "gc.lock", lockWaitMs);
    if (!k_GcLock.Locked())
    {
        return;
    }
    struct CacheEntry
    {
        std::string m_Key;
        Fs::file_time_type m_Mtime = Fs::file_time_type::min();
        std::vector<std::pair<Fs::path, uint64_t>> m_Files;
    };
    std::unordered_map<std::string, CacheEntry> groups;
    uint64_t totalBytes = 0;
    const auto k_Now = Fs::file_time_type::clock::now();
    const auto k_ScanFile = [&](const Fs::path& file, const std::string& groupKey)
    {
        std::error_code ec;
        const auto k_St = Fs::symlink_status(file, ec);
        if (ec || !Fs::is_regular_file(k_St))
        {
            return;
        }
        const auto k_Fname = file.filename().string();
        if (k_Fname == "merge.lock" || k_Fname == "gc.lock" || k_Fname == "gc.stamp")
        {
            return;
        }
        const auto k_Mt = Fs::last_write_time(file, ec);
        if (ec)
        {
            return;
        }
        // Skip in-flight temp files unless abandoned for > 5 minutes.
        if (!k_Fname.empty() && k_Fname[0] == '.')
        {
            if (k_Now - k_Mt > std::chrono::minutes(5))
            {
                Fs::remove(file, ec);
            }
            return;
        }
        const uint64_t k_Sz = Fs::file_size(file, ec);
        if (ec)
        {
            return;
        }
        auto& g = groups[groupKey];
        if (g.m_Key.empty())
        {
            g.m_Key = groupKey;
        }
        if (k_Mt > g.m_Mtime)
        {
            g.m_Mtime = k_Mt;
        }
        g.m_Files.emplace_back(file, k_Sz);
        totalBytes += k_Sz;
    };
    const Fs::directory_iterator k_DirEnd;
    std::error_code ec;
    for (const char* sharded : {"obj", "copy"})
    {
        const Fs::path k_Top = m_Root / sharded;
        ec.clear();
        if (!Fs::is_directory(Fs::symlink_status(k_Top, ec)) || ec)
        {
            continue;
        }
        for (Fs::directory_iterator shardIt(k_Top, ec); !ec && shardIt != k_DirEnd; shardIt.increment(ec))
        {
            std::error_code shardEc;
            const Fs::path k_ShardPath = shardIt->path();
            if (!Fs::is_directory(Fs::symlink_status(k_ShardPath, shardEc)) || shardEc)
            {
                continue;
            }
            const std::string k_ShardName = k_ShardPath.filename().string();
            std::error_code innerEc;
            for (Fs::directory_iterator fileIt(k_ShardPath, innerEc); !innerEc && fileIt != k_DirEnd;
                 fileIt.increment(innerEc))
            {
                const std::string k_Key =
                    std::string(sharded) + "/" + k_ShardName + "/" + fileIt->path().stem().string();
                k_ScanFile(fileIt->path(), k_Key);
            }
        }
    }
    const Fs::path k_SumDir = m_Root / "summary";
    ec.clear();
    if (Fs::is_directory(Fs::symlink_status(k_SumDir, ec)) && !ec)
    {
        for (Fs::directory_iterator fileIt(k_SumDir, ec); !ec && fileIt != k_DirEnd; fileIt.increment(ec))
        {
            k_ScanFile(fileIt->path(), "summary/" + fileIt->path().stem().string());
        }
    }
    const Fs::path k_SnapDir = m_Root / "snapshot";
    ec.clear();
    if (Fs::is_directory(Fs::symlink_status(k_SnapDir, ec)) && !ec)
    {
        for (Fs::directory_iterator fileIt(k_SnapDir, ec); !ec && fileIt != k_DirEnd; fileIt.increment(ec))
        {
            k_ScanFile(fileIt->path(), "snapshot/" + fileIt->path().stem().string());
        }
    }
    if (totalBytes > maxBytes)
    {
        std::vector<CacheEntry*> ordered;
        ordered.reserve(groups.size());
        for (auto& [k_Unused, entry] : groups)
        {
            ordered.push_back(&entry);
        }
        std::sort(ordered.begin(), ordered.end(),
                  [](const CacheEntry* a, const CacheEntry* b)
                  {
                      if (a->m_Mtime != b->m_Mtime)
                      {
                          return a->m_Mtime < b->m_Mtime;
                      }
                      return a->m_Key < b->m_Key;
                  });
        for (const CacheEntry* entry : ordered)
        {
            if (totalBytes <= maxBytes)
            {
                break;
            }
            for (const auto& [k_F, k_FSz] : entry->m_Files)
            {
                ec.clear();
                const bool k_Removed = Fs::remove(k_F, ec);
                if (!ec && k_Removed)
                {
                    totalBytes = totalBytes > k_FSz ? totalBytes - k_FSz : 0;
                }
            }
        }
    }
    // Record last GC time in `gc.stamp` (best effort).
    const Fs::path k_Stamp = m_Root / "gc.stamp";
    if (Fs::is_regular_file(Fs::symlink_status(k_Stamp, ec)) && !ec)
    {
        TouchMtimeBestEffort(k_Stamp);
    }
    else
    {
        (void)WriteAndPublishBestEffort(k_Stamp, "1\n");
    }
}

} // namespace Agni
