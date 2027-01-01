#include "daemon/DaemonBudget.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
// windows.h before process.h
#include <process.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <poll.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#include "base/Digest.hpp"
#include "Daemon.hpp"
#include "daemon/DaemonCache.hpp"
#include "daemon/Lru.hpp"
#include "daemon/MetadataCache.hpp"
#include "daemon/ServerSpawn.hpp"
#include "daemon/Transport.hpp"
#include "daemon/WarmProgram.hpp"
#include "daemon/WireProtocol.hpp"
#include "model/BodyEffects.hpp"
#include "model/BodySummary.hpp"
#include "model/Function.hpp"
#include "model/Program.hpp"
#include "model/SurfaceHash.hpp"
#include "model/Unit.hpp"
#include "partition/Reachability.hpp"
#include "platform/Environment.hpp"
#include "source/SourceFile.hpp"

namespace Agni::DaemonInternal
{
auto ResolveEffectiveCgroupLimitBytes(const std::filesystem::path& procCgroupPath,
                                      const std::filesystem::path& cgroupRoot) -> std::optional<uint64_t>;
} // namespace Agni::DaemonInternal

namespace
{

namespace Fs = std::filesystem;

constexpr uint64_t k_KiB = uint64_t{1} << 10U;
constexpr uint64_t k_MiB = uint64_t{1} << 20U;
constexpr uint64_t k_GiB = uint64_t{1} << 30U;

void Fail(std::string_view message)
{
    std::cerr << "FAIL: " << message << '\n';
}

auto Require(bool condition, std::string_view message) -> bool
{
    if (!condition)
    {
        Fail(message);
    }
    return condition;
}

auto ComputeWatermark(uint64_t targetBytes, uint64_t percent) -> uint64_t
{
    return (targetBytes / 100ULL) * percent + ((targetBytes % 100ULL) * percent) / 100ULL;
}

auto MakeEnforceConfig(uint64_t workerTargetBytes, uint32_t maxWorkers = 1U, uint8_t disabledMask = 0U)
    -> Agni::DaemonBudgetConfig
{
    Agni::DaemonBudgetConfig cfg;
    cfg.m_Profile = Agni::DaemonBudgetProfile::Explicit;
    cfg.m_Mode = Agni::DaemonBudgetMode::Enforce;
    cfg.m_ProfileName = "explicit";
    cfg.m_Source = "test";
    cfg.m_MaxWorkers = maxWorkers;
    cfg.m_CombinedTargetBytes = workerTargetBytes * static_cast<uint64_t>(maxWorkers);
    cfg.m_WorkerTargetBytes = workerTargetBytes;
    cfg.m_HighWatermarkBytes = ComputeWatermark(workerTargetBytes, 90ULL);
    cfg.m_LowWatermarkBytes = ComputeWatermark(workerTargetBytes, 75ULL);
    cfg.m_DisabledOwnersMask = disabledMask;
    return cfg;
}

auto MakeWarmEntry(std::string contextKey, size_t payloadBytes, char fillByte = 'x')
    -> std::unique_ptr<Agni::WarmProgramEntry>
{
    auto entry = std::make_unique<Agni::WarmProgramEntry>();
    entry->m_ContextKey = std::move(contextKey);
    entry->m_Program = std::make_unique<Agni::Program>();
    if (payloadBytes > 0)
    {
        auto unit = std::make_unique<Agni::Unit>();
        unit->m_Storage = std::make_unique<Agni::Source>();
        unit->m_Storage->m_Text.assign(std::max<size_t>(payloadBytes / 12ULL, 1ULL), fillByte);
        unit->m_Source = unit->m_Storage.get();
        entry->m_Program->m_Units.push_back(std::move(unit));
    }
    return entry;
}

auto MakeWarmEntryWithTag(std::string contextKey, std::string tag, size_t extraBytes = 0)
    -> std::unique_ptr<Agni::WarmProgramEntry>
{
    auto entry = MakeWarmEntry(std::move(contextKey), extraBytes, 'p');
    entry->m_UnitInputs.push_back(std::move(tag));
    return entry;
}

auto MakeSummaryFile(size_t depCount) -> Agni::SummaryFile
{
    Agni::SummaryFile file;
    Agni::UnitSummary unit;
    unit.m_Deps.resize(depCount);
    for (size_t i = 0; i < depCount; ++i)
    {
        unit.m_Deps[i][0] = static_cast<unsigned char>(i & 0xFFU);
    }
    file.m_Units.push_back(std::move(unit));
    return file;
}

class EnvOverrideGuard
{
public:
    explicit EnvOverrideGuard(std::string key) : m_Key(std::move(key))
    {
        auto prev = Agni::TryEnvironmentValue(m_Key.c_str());
        if (prev.has_value())
        {
            m_Previous = std::move(*prev);
        }
        (void)Agni::ProcessVariable(m_Key).Apply();
    }

    ~EnvOverrideGuard()
    {
        if (m_Previous.has_value())
        {
            (void)Agni::ProcessVariable(m_Key, *m_Previous).Apply();
        }
        else
        {
            (void)Agni::ProcessVariable(m_Key).Apply();
        }
    }

    EnvOverrideGuard(const EnvOverrideGuard&) = delete;
    auto operator=(const EnvOverrideGuard&) -> EnvOverrideGuard& = delete;

private:
    std::string m_Key;
    std::optional<std::string> m_Previous;
};

class TempSummaryFiles
{
public:
    TempSummaryFiles()
    {
        static std::atomic<uint64_t> counter{0};
        std::error_code ec;
        const Fs::path k_Base = Fs::temp_directory_path(ec);
        if (ec)
        {
            return;
        }
#ifdef _WIN32
        const uint64_t k_Pid = static_cast<uint64_t>(_getpid());
#else
        const uint64_t k_Pid = static_cast<uint64_t>(getpid());
#endif
        for (int attempt = 0; attempt < 128; ++attempt)
        {
            const uint64_t k_Seq = counter.fetch_add(1, std::memory_order_relaxed);
            const auto k_Stamp = static_cast<uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
            const Fs::path k_Candidate = k_Base / ("agni_daemon_budget_tests-" + std::to_string(k_Pid) + "-" +
                                                   std::to_string(k_Stamp) + "-" + std::to_string(k_Seq));
            ec.clear();
            if (Fs::create_directory(k_Candidate, ec) && !ec)
            {
                m_Dir = k_Candidate;
                return;
            }
        }
    }

    ~TempSummaryFiles()
    {
        if (!m_Dir.empty())
        {
            std::error_code ec;
            Fs::remove_all(m_Dir, ec);
        }
    }

    TempSummaryFiles(const TempSummaryFiles&) = delete;
    auto operator=(const TempSummaryFiles&) -> TempSummaryFiles& = delete;

    [[nodiscard]]
    auto CreateFile(std::string_view name) const -> Fs::path
    {
        const Fs::path k_Path = m_Dir / name;
        std::ofstream out(k_Path, std::ios::binary);
        out << name;
        out.flush();
        return k_Path;
    }

private:
    Fs::path m_Dir;
};

auto ExpectedClampedNonExplicit(uint64_t rawBytes, uint64_t osLimitBytes) -> uint64_t
{
    if (osLimitBytes > 0 && rawBytes > osLimitBytes / 2ULL)
    {
        return std::max<uint64_t>(Agni::k_DaemonBudgetMinBytes, osLimitBytes / 2ULL);
    }
    return rawBytes;
}

auto ExpectedClampedExplicit(uint64_t rawBytes, uint64_t osLimitBytes) -> uint64_t
{
    if (osLimitBytes >= Agni::k_DaemonBudgetMinBytes * 2ULL)
    {
        const uint64_t k_Cap = (osLimitBytes / 4ULL) * 3ULL + ((osLimitBytes % 4ULL) * 3ULL) / 4ULL;
        if (rawBytes > k_Cap)
        {
            return std::max<uint64_t>(Agni::k_DaemonBudgetMinBytes, k_Cap);
        }
    }
    return rawBytes;
}

auto TestParseDaemonBudgetSize() -> bool
{
    using Agni::ParseDaemonBudgetSize;

    const std::array<std::pair<std::string_view, uint64_t>, 12> k_Valid = {{
        {"64KiB", 64ULL * k_KiB},
        {"64kib", 64ULL * k_KiB},
        {"128K", 128ULL * k_KiB},
        {"256kb", 256ULL * k_KiB},
        {"512MiB", 512ULL * k_MiB},
        {"1m", 1ULL * k_MiB},
        {"2MB", 2ULL * k_MiB},
        {"2GiB", 2ULL * k_GiB},
        {"4G", 4ULL * k_GiB},
        {"1048576", 1048576ULL},
        {"65536b", 65536ULL},
        {"  128MiB \t", 128ULL * k_MiB},
    }};
    for (const auto& [k_Text, k_Expected] : k_Valid)
    {
        const auto k_Parsed = ParseDaemonBudgetSize(k_Text);
        if (!Require(k_Parsed.has_value() && *k_Parsed == k_Expected, "ParseDaemonBudgetSize valid input mismatch"))
        {
            std::cerr << "  input='" << k_Text << "' expected=" << k_Expected << '\n';
            return false;
        }
    }

    const std::array<std::string_view, 12> k_Invalid = {
        "",
        "   ",
        "0",
        "10B",
        "65535",
        "-64MiB",
        "65GiB",
        "999999999999999999999999GiB",
        "18446744073709551616",
        "abc",
        "12MiBx",
        "12.5MiB",
    };
    for (const std::string_view k_Text : k_Invalid)
    {
        const auto k_Parsed = ParseDaemonBudgetSize(k_Text);
        if (!Require(!k_Parsed.has_value(), "ParseDaemonBudgetSize accepted invalid input"))
        {
            std::cerr << "  input='" << k_Text << "'\n";
            return false;
        }
    }
    return true;
}

auto TestProfilesAndConfigResolution() -> bool
{
    using Agni::DaemonBudgetMode;
    using Agni::DaemonBudgetProfile;
    using Agni::DaemonCacheOwner;
    using Agni::ParseDaemonBudgetMode;
    using Agni::ParseDaemonBudgetProfile;
    using Agni::ParseDaemonDisabledOwnersMask;
    using Agni::ResolveDaemonBudgetConfig;

    const EnvOverrideGuard k_ClearProfile("AGNI_DAEMON_PROFILE");
    const EnvOverrideGuard k_ClearBudget("AGNI_DAEMON_CACHE_BUDGET");
    const EnvOverrideGuard k_ClearMode("AGNI_DAEMON_BUDGET_MODE");
    const EnvOverrideGuard k_ClearDisable("AGNI_DAEMON_CACHE_DISABLE");

    if (!Require(ParseDaemonBudgetProfile("low") == DaemonBudgetProfile::Low &&
                     ParseDaemonBudgetProfile("BALANCED") == DaemonBudgetProfile::Balanced &&
                     ParseDaemonBudgetProfile("Performance") == DaemonBudgetProfile::Performance &&
                     ParseDaemonBudgetProfile("workstation") == DaemonBudgetProfile::Workstation &&
                     !ParseDaemonBudgetProfile("") && !ParseDaemonBudgetProfile("extreme"),
                 "ParseDaemonBudgetProfile mismatch"))
    {
        return false;
    }

    if (!Require(ParseDaemonBudgetMode("enforce") == DaemonBudgetMode::Enforce &&
                     ParseDaemonBudgetMode("ACCOUNTING") == DaemonBudgetMode::Accounting &&
                     ParseDaemonBudgetMode("Off") == DaemonBudgetMode::Off && !ParseDaemonBudgetMode("") &&
                     !ParseDaemonBudgetMode("bogus"),
                 "ParseDaemonBudgetMode mismatch"))
    {
        return false;
    }

    const uint8_t k_ProgMask = ParseDaemonDisabledOwnersMask("programs");
    const uint8_t k_MultiMask = ParseDaemonDisabledOwnersMask("stat, summaries");
    const uint8_t k_AllMask = ParseDaemonDisabledOwnersMask("all");
    const uint8_t k_ProgBit = static_cast<uint8_t>(1U << static_cast<uint8_t>(DaemonCacheOwner::Programs));
    const uint8_t k_StatBit = static_cast<uint8_t>(1U << static_cast<uint8_t>(DaemonCacheOwner::StatIndex));
    const uint8_t k_SumBit = static_cast<uint8_t>(1U << static_cast<uint8_t>(DaemonCacheOwner::Summaries));
    if (!Require(ParseDaemonDisabledOwnersMask("") == 0U && k_ProgMask == k_ProgBit &&
                     k_MultiMask == static_cast<uint8_t>(k_StatBit | k_SumBit) && (k_AllMask & k_ProgBit) != 0U &&
                     (k_AllMask & k_StatBit) != 0U && (k_AllMask & k_SumBit) != 0U,
                 "ParseDaemonDisabledOwnersMask mismatch"))
    {
        return false;
    }

    const std::array<std::pair<std::string_view, uint64_t>, 4> k_Profiles = {{
        {"low", 512ULL * k_MiB},
        {"balanced", 2048ULL * k_MiB},
        {"performance", 4096ULL * k_MiB},
        {"workstation", 8192ULL * k_MiB},
    }};
    for (const auto& [k_Name, k_RawBytes] : k_Profiles)
    {
        const auto k_Cfg = ResolveDaemonBudgetConfig(k_Name, std::nullopt, 4U);
        const uint64_t k_ExpCombined = ExpectedClampedNonExplicit(k_RawBytes, k_Cfg.m_OsMemoryLimitBytes);
        const uint64_t k_ExpWorker = std::max<uint64_t>(Agni::k_DaemonBudgetMinBytes, k_ExpCombined / 4ULL);
        if (!Require(k_Cfg.m_CombinedTargetBytes == k_ExpCombined && k_Cfg.m_WorkerTargetBytes == k_ExpWorker &&
                         k_Cfg.m_MaxWorkers == 4U && k_Cfg.m_Mode == DaemonBudgetMode::Enforce &&
                         k_Cfg.m_Source.starts_with("cli_profile") &&
                         k_Cfg.m_HighWatermarkBytes == ComputeWatermark(k_ExpWorker, 90ULL) &&
                         k_Cfg.m_LowWatermarkBytes == ComputeWatermark(k_ExpWorker, 75ULL),
                     "ResolveDaemonBudgetConfig profile mismatch"))
        {
            std::cerr << "  profile=" << k_Name << " combined=" << k_Cfg.m_CombinedTargetBytes
                      << " expected=" << k_ExpCombined << " worker=" << k_Cfg.m_WorkerTargetBytes
                      << " source=" << k_Cfg.m_Source << '\n';
            return false;
        }
    }

    const auto k_Cfg2G = ResolveDaemonBudgetConfig(std::nullopt, 2ULL * k_GiB, 4U);
    const uint64_t k_Exp2G = ExpectedClampedExplicit(2ULL * k_GiB, k_Cfg2G.m_OsMemoryLimitBytes);
    const uint64_t k_Exp2GWorker = std::max<uint64_t>(Agni::k_DaemonBudgetMinBytes, k_Exp2G / 4ULL);
    if (!Require(k_Cfg2G.m_Profile == DaemonBudgetProfile::Explicit && k_Cfg2G.m_CombinedTargetBytes == k_Exp2G &&
                     k_Cfg2G.m_WorkerTargetBytes == k_Exp2GWorker && k_Cfg2G.m_Source.starts_with("cli_budget"),
                 "ResolveDaemonBudgetConfig explicit 2GiB/4 mismatch"))
    {
        return false;
    }

    const auto k_Cfg64M = ResolveDaemonBudgetConfig(std::nullopt, 64ULL * k_MiB, 1U);
    const uint64_t k_Exp64M = ExpectedClampedExplicit(64ULL * k_MiB, k_Cfg64M.m_OsMemoryLimitBytes);
    if (!Require(k_Cfg64M.m_CombinedTargetBytes == k_Exp64M && k_Cfg64M.m_WorkerTargetBytes == k_Exp64M &&
                     k_Cfg64M.m_MaxWorkers == 1U &&
                     k_Cfg64M.m_HighWatermarkBytes == ComputeWatermark(k_Exp64M, 90ULL) &&
                     k_Cfg64M.m_LowWatermarkBytes == ComputeWatermark(k_Exp64M, 75ULL),
                 "ResolveDaemonBudgetConfig explicit 64MiB/1 mismatch"))
    {
        return false;
    }

    return true;
}

auto TestSegmentedLru() -> bool
{
    Agni::DaemonLru<std::string, int> lru(5, 500);

    const auto k_Oversize = lru.PutTracked("too-big", 999, 501);
    if (!Require(!k_Oversize.m_Admitted && lru.Size() == 0, "DaemonLru should reject oversize item"))
    {
        return false;
    }

    const auto k_InsA = lru.PutTracked("a", 1, 100);
    if (!Require(k_InsA.m_Admitted && k_InsA.m_EvictedCount == 0 && lru.ProbationarySize() == 1 &&
                     lru.ProtectedSize() == 0,
                 "new entry must enter probationary segment"))
    {
        return false;
    }

    bool promoted = false;
    const int* valA = lru.Get("a", &promoted);
    if (!Require(valA != nullptr && *valA == 1 && promoted && lru.ProtectedSize() == 1 && lru.ProbationarySize() == 0,
                 "second access must promote probationary entry to protected"))
    {
        return false;
    }

    valA = lru.Get("a", &promoted);
    if (!Require(valA != nullptr && !promoted && lru.ProtectedSize() == 1,
                 "already-protected entry must not report promotion again"))
    {
        return false;
    }

    (void)lru.PutTracked("b", 2, 100); // probationary LRU
    (void)lru.PutTracked("c", 3, 100); // probationary MRU
    if (!Require(lru.ProtectedSize() == 1 && lru.ProbationarySize() == 2 && lru.TotalBytes() == 300,
                 "unexpected segment sizes before eviction"))
    {
        return false;
    }

    size_t evictedBytes = 0;
    if (!Require(lru.EvictOldest(&evictedBytes) && evictedBytes == 100, "EvictOldest failed on non-empty LRU"))
    {
        return false;
    }
    if (!Require(lru.Get("b") == nullptr && lru.Get("a") != nullptr && lru.Get("c") != nullptr,
                 "EvictOldest must evict probationary LRU before protected LRU"))
    {
        return false;
    }

    // Evict remaining entries down to empty.
    while (lru.EvictOldest(&evictedBytes))
    {
        if (!Require(evictedBytes == 100, "unexpected evicted byte count"))
        {
            return false;
        }
    }
    if (!Require(lru.Size() == 0 && lru.TotalBytes() == 0 && !lru.EvictOldest(&evictedBytes),
                 "EvictOldest on empty LRU must return false"))
    {
        return false;
    }

    // SetLimits tightens capacity for subsequent insertions.
    lru.SetLimits(2, 200);
    (void)lru.PutTracked("x", 10, 100);
    (void)lru.PutTracked("y", 20, 100);
    const auto k_InsZ = lru.PutTracked("z", 30, 100);
    if (!Require(k_InsZ.m_Admitted && k_InsZ.m_EvictedCount == 1 && k_InsZ.m_EvictedBytes == 100 && lru.Size() == 2 &&
                     lru.TotalBytes() == 200,
                 "SetLimits must bound subsequent insertions"))
    {
        return false;
    }

    return true;
}

auto TestPressureTrimAndOversizeBlock() -> bool
{
    const TempSummaryFiles k_TempFiles;
    Agni::DaemonCacheEvictAll();
    Agni::DaemonSetRequestCancelled(false);
    Agni::DaemonClearTransientBytes();

    const uint64_t k_BudgetBytes = 128ULL * k_KiB;
    Agni::DaemonConfigureBudget(MakeEnforceConfig(k_BudgetBytes, 1U, 0U));
    const auto k_BeforePressure = Agni::DaemonGetBudgetSnapshot();

    for (int i = 0; i < 8; ++i)
    {
        Agni::WarmProgramLease lease;
        lease.m_ContextKey = "trim-prog-" + std::to_string(i);
        lease.m_Generation = 0;
        lease.m_Entry = MakeWarmEntry(lease.m_ContextKey, 24ULL * k_KiB);
        (void)Agni::DaemonPublishWarmProgram(std::move(lease));
    }

    Agni::Digest secret{};
    secret[0] = 0x5AU;
    for (int i = 0; i < 4; ++i)
    {
        const Fs::path k_SumPath = k_TempFiles.CreateFile("sum_" + std::to_string(i) + ".agnisum");
        Agni::DaemonStoreSummaryFile(k_SumPath, secret, MakeSummaryFile(768));
    }

    const auto k_SnapAfterPressure = Agni::DaemonGetBudgetSnapshot();
    if (!Require(k_SnapAfterPressure.m_RetainedBytes <= k_SnapAfterPressure.m_Config.m_WorkerTargetBytes,
                 "idle retained bytes exceeded worker budget after pressure"))
    {
        std::cerr << "  retained=" << k_SnapAfterPressure.m_RetainedBytes
                  << " target=" << k_SnapAfterPressure.m_Config.m_WorkerTargetBytes << '\n';
        return false;
    }
    if (!Require(k_SnapAfterPressure.m_Trims > k_BeforePressure.m_Trims ||
                     k_SnapAfterPressure.m_TotalEvictions > k_BeforePressure.m_TotalEvictions,
                 "expected trims or evictions under tight 128 KiB budget"))
    {
        return false;
    }

    const uint64_t k_BlockedBefore = k_SnapAfterPressure.m_TotalAdmitBlocked;
    Agni::WarmProgramLease oversize;
    oversize.m_ContextKey = "oversize-prog";
    oversize.m_Generation = 0;
    oversize.m_Entry = MakeWarmEntry(oversize.m_ContextKey, 256ULL * k_KiB);
    (void)Agni::DaemonPublishWarmProgram(std::move(oversize));

    const auto k_SnapAfterOversize = Agni::DaemonGetBudgetSnapshot();
    if (!Require(k_SnapAfterOversize.m_TotalAdmitBlocked > k_BlockedBefore &&
                     k_SnapAfterOversize.m_RetainedBytes <= k_SnapAfterOversize.m_Config.m_WorkerTargetBytes,
                 "oversize single item must be blocked without exceeding budget"))
    {
        std::cerr << "  blockedBefore=" << k_BlockedBefore
                  << " blockedAfter=" << k_SnapAfterOversize.m_TotalAdmitBlocked
                  << " retained=" << k_SnapAfterOversize.m_RetainedBytes << '\n';
        return false;
    }

    const std::string k_Json = Agni::FormatDaemonBudgetSummaryJson(k_SnapAfterOversize);
    if (!Require(!k_Json.empty() && k_Json.front() == '{' && k_Json.back() == '}' &&
                     k_Json.find("\"worker_target_bytes\"") != std::string::npos &&
                     k_Json.find("\"owners\"") != std::string::npos &&
                     k_Json.find("\"programs\"") != std::string::npos &&
                     k_Json.find("\"summaries\"") != std::string::npos,
                 "FormatDaemonBudgetSummaryJson missing expected keys"))
    {
        return false;
    }

    return true;
}

auto TestModesAndOwnerDisable() -> bool
{
    const TempSummaryFiles k_TempFiles;

    // Accounting mode: tracks retained bytes without evicting or blocking.
    Agni::DaemonCacheEvictAll();
    auto accCfg = MakeEnforceConfig(64ULL * k_KiB, 1U, 0U);
    accCfg.m_Mode = Agni::DaemonBudgetMode::Accounting;
    Agni::DaemonConfigureBudget(accCfg);
    const auto k_AccBefore = Agni::DaemonGetBudgetSnapshot();
    for (int i = 0; i < 3; ++i)
    {
        Agni::WarmProgramLease lease;
        lease.m_ContextKey = "acct-" + std::to_string(i);
        lease.m_Generation = 0;
        lease.m_Entry = MakeWarmEntry(lease.m_ContextKey, 32ULL * k_KiB);
        (void)Agni::DaemonPublishWarmProgram(std::move(lease));
    }
    const auto k_AccSnap = Agni::DaemonGetBudgetSnapshot();
    if (!Require(k_AccSnap.m_RetainedBytes > k_AccSnap.m_Config.m_WorkerTargetBytes &&
                     k_AccSnap.m_Trims == k_AccBefore.m_Trims &&
                     k_AccSnap.m_TotalAdmitBlocked == k_AccBefore.m_TotalAdmitBlocked,
                 "Accounting mode must track retained bytes without trimming or blocking"))
    {
        std::cerr << "  retained=" << k_AccSnap.m_RetainedBytes << " target=" << k_AccSnap.m_Config.m_WorkerTargetBytes
                  << " trimsDelta=" << (k_AccSnap.m_Trims - k_AccBefore.m_Trims)
                  << " blockedDelta=" << (k_AccSnap.m_TotalAdmitBlocked - k_AccBefore.m_TotalAdmitBlocked) << '\n';
        return false;
    }

    // Off mode: blocks all new admissions.
    Agni::DaemonCacheEvictAll();
    auto offCfg = MakeEnforceConfig(1ULL * k_MiB, 1U, 0U);
    offCfg.m_Mode = Agni::DaemonBudgetMode::Off;
    Agni::DaemonConfigureBudget(offCfg);
    {
        Agni::WarmProgramLease lease;
        lease.m_ContextKey = "off-prog";
        lease.m_Generation = 0;
        lease.m_Entry = MakeWarmEntry(lease.m_ContextKey, 8ULL * k_KiB);
        (void)Agni::DaemonPublishWarmProgram(std::move(lease));
    }
    Agni::Digest secret{};
    secret[0] = 0x11U;
    const Fs::path k_OffSumPath = k_TempFiles.CreateFile("off_sum.agnisum");
    Agni::DaemonStoreSummaryFile(k_OffSumPath, secret, MakeSummaryFile(16));
    const auto k_OffSnap = Agni::DaemonGetBudgetSnapshot();
    if (!Require(k_OffSnap.m_RetainedBytes == 0 && Agni::DaemonCacheTotalEntries() == 0,
                 "Off mode must block all new cache admissions"))
    {
        return false;
    }

    // Disabled owner mask: block Programs while allowing Summaries.
    Agni::DaemonCacheEvictAll();
    const uint8_t k_DisablePrograms = Agni::ParseDaemonDisabledOwnersMask("programs");
    Agni::DaemonConfigureBudget(MakeEnforceConfig(1ULL * k_MiB, 1U, k_DisablePrograms));
    {
        Agni::WarmProgramLease lease;
        lease.m_ContextKey = "disabled-prog";
        lease.m_Generation = 0;
        lease.m_Entry = MakeWarmEntry(lease.m_ContextKey, 8ULL * k_KiB);
        (void)Agni::DaemonPublishWarmProgram(std::move(lease));
    }
    const Fs::path k_AllowedSumPath = k_TempFiles.CreateFile("allowed_sum.agnisum");
    Agni::DaemonStoreSummaryFile(k_AllowedSumPath, secret, MakeSummaryFile(32));
    const auto k_DisSnap = Agni::DaemonGetBudgetSnapshot();
    const size_t k_ProgIdx = static_cast<size_t>(Agni::DaemonCacheOwner::Programs);
    const size_t k_SumIdx = static_cast<size_t>(Agni::DaemonCacheOwner::Summaries);
    if (!Require(k_DisSnap.m_Owners[k_ProgIdx].m_Entries == 0 && k_DisSnap.m_Owners[k_SumIdx].m_Entries >= 1,
                 "disabled Programs mask must block Programs while allowing Summaries"))
    {
        std::cerr << "  programs=" << k_DisSnap.m_Owners[k_ProgIdx].m_Entries
                  << " summaries=" << k_DisSnap.m_Owners[k_SumIdx].m_Entries << '\n';
        return false;
    }

    return true;
}

auto TestGenerationLeasesAndStalePublish() -> bool
{
    Agni::DaemonCacheEvictAll();
    Agni::DaemonSetRequestCancelled(false);
    Agni::DaemonConfigureBudget(MakeEnforceConfig(4ULL * k_MiB, 1U, 0U));

    const std::string k_Key = "gen-lease-key";
    {
        Agni::WarmProgramLease prime;
        prime.m_ContextKey = k_Key;
        prime.m_Generation = 0;
        prime.m_Entry = MakeWarmEntryWithTag(k_Key, "v0", 8ULL * k_KiB);
        if (!Require(Agni::DaemonPublishWarmProgram(std::move(prime)), "initial generation publish failed"))
        {
            return false;
        }
    }

    const auto k_SnapBefore = Agni::DaemonGetBudgetSnapshot();
    auto leaseA = Agni::DaemonAcquireWarmProgram(k_Key);
    const uint64_t k_GenG = leaseA.m_Generation;
    if (!Require(leaseA.m_Entry != nullptr && leaseA.m_Pin.Active(), "lease A must acquire primed entry"))
    {
        return false;
    }

    auto leaseB = Agni::DaemonAcquireWarmProgram(k_Key);
    if (!Require(leaseB.m_Generation == k_GenG, "lease B must observe same generation G"))
    {
        return false;
    }
    leaseB.m_Entry = MakeWarmEntryWithTag(k_Key, "from-B", 8ULL * k_KiB);
    if (!Require(Agni::DaemonPublishWarmProgram(std::move(leaseB)), "lease B publish at gen G must succeed"))
    {
        return false;
    }

    // Lease A attempts stale publish with gen G after B bumped gen to G+1.
    leaseA.m_Entry = MakeWarmEntryWithTag(k_Key, "stale-A", 8ULL * k_KiB);
    const bool k_StaleAccepted = Agni::DaemonPublishWarmProgram(std::move(leaseA));
    const auto k_SnapAfterStale = Agni::DaemonGetBudgetSnapshot();
    if (!Require(!k_StaleAccepted &&
                     k_SnapAfterStale.m_StalePublishSuppressed == k_SnapBefore.m_StalePublishSuppressed + 1 &&
                     k_SnapAfterStale.m_PinnedCount == 0 && k_SnapAfterStale.m_PinnedBytes == 0,
                 "stale publish must be rejected and increment suppressed counter"))
    {
        std::cerr << "  staleAccepted=" << k_StaleAccepted
                  << " suppressed=" << k_SnapAfterStale.m_StalePublishSuppressed
                  << " pinnedCount=" << k_SnapAfterStale.m_PinnedCount << '\n';
        return false;
    }

    // Verify B's entry stayed intact.
    auto leaseC = Agni::DaemonAcquireWarmProgram(k_Key);
    const bool k_Intact = leaseC.m_Entry != nullptr && !leaseC.m_Entry->m_UnitInputs.empty() &&
                          leaseC.m_Entry->m_UnitInputs[0] == "from-B" && leaseC.m_Generation == k_GenG + 1;
    leaseC.m_Pin.Release();
    return Require(k_Intact, "B's published entry must remain intact after stale publish rejection");
}

auto TestPinReleaseAndCancellation() -> bool
{
    Agni::DaemonCacheEvictAll();
    Agni::DaemonSetRequestCancelled(false);
    Agni::DaemonClearTransientBytes();
    Agni::DaemonConfigureBudget(MakeEnforceConfig(4ULL * k_MiB, 1U, 0U));

    const std::string k_Key = "pin-cancel-key";
    const auto k_PublishFresh = [&]() -> bool
    {
        Agni::WarmProgramLease seed = Agni::DaemonAcquireWarmProgram(k_Key);
        seed.m_Entry = MakeWarmEntryWithTag(k_Key, "fresh", 16ULL * k_KiB);
        return Agni::DaemonPublishWarmProgram(std::move(seed));
    };

    // 1. Normal scope drop releases pin automatically.
    if (!Require(k_PublishFresh(), "seed publish for normal drop failed"))
    {
        return false;
    }
    {
        const auto k_Lease = Agni::DaemonAcquireWarmProgram(k_Key);
        const auto k_PinnedSnap = Agni::DaemonGetBudgetSnapshot();
        if (!Require(k_Lease.m_Pin.Active() && k_PinnedSnap.m_PinnedCount == 1 && k_PinnedSnap.m_PinnedBytes > 0,
                     "active lease must increment pinned count and bytes"))
        {
            return false;
        }
    }
    auto snap = Agni::DaemonGetBudgetSnapshot();
    if (!Require(snap.m_PinnedCount == 0 && snap.m_PinnedBytes == 0, "normal scope exit must release warm pin"))
    {
        return false;
    }

    // 2. Explicit error-path drop releases pin safely (double release is no-op).
    if (!Require(k_PublishFresh(), "seed publish for error drop failed"))
    {
        return false;
    }
    {
        auto lease = Agni::DaemonAcquireWarmProgram(k_Key);
        lease.m_Entry.reset();
        lease.m_Pin.Release();
        lease.m_Pin.Release();
        snap = Agni::DaemonGetBudgetSnapshot();
        if (!Require(snap.m_PinnedCount == 0 && snap.m_PinnedBytes == 0,
                     "explicit pin release must clear pinned count and bytes"))
        {
            return false;
        }
    }

    // 3. Cancellation blocks publish and releases pin.
    if (!Require(k_PublishFresh(), "seed publish for cancellation failed"))
    {
        return false;
    }
    const uint64_t k_CancelsBefore = Agni::DaemonGetBudgetSnapshot().m_Cancellations;
    {
        auto lease = Agni::DaemonAcquireWarmProgram(k_Key);
        Agni::DaemonNoteRequestCancelled();
        const bool k_IsCancelled = Agni::DaemonIsRequestCancelled();
        const bool k_StageCancelled = Agni::DaemonCheckCancelStage("after_warm");
        const bool k_Published = Agni::DaemonPublishWarmProgram(std::move(lease));
        if (!Require(k_IsCancelled && k_StageCancelled && !k_Published,
                     "cancelled request must not publish warm entry"))
        {
            Agni::DaemonSetRequestCancelled(false);
            return false;
        }
    }
    snap = Agni::DaemonGetBudgetSnapshot();
    Agni::DaemonSetRequestCancelled(false);
    if (!Require(snap.m_Cancellations >= k_CancelsBefore + 1 && snap.m_PinnedCount == 0 && snap.m_PinnedBytes == 0,
                 "cancelled publish must release pin and increment cancellations"))
    {
        return false;
    }

    // 4. Transient bytes accounting.
    Agni::DaemonNoteTransientBytes(4096ULL);
    const auto k_TransSnap = Agni::DaemonGetBudgetSnapshot();
    Agni::DaemonClearTransientBytes();
    const auto k_ClearedSnap = Agni::DaemonGetBudgetSnapshot();
    return Require(k_TransSnap.m_TransientBytes >= 4096ULL && k_TransSnap.m_PeakTransientBytes >= 4096ULL &&
                       k_ClearedSnap.m_TransientBytes == 0,
                   "transient byte accounting mismatch");
}

auto TestSummaryAndReachSizeEstimates() -> bool
{
    const TempSummaryFiles k_TempFiles;
    Agni::DaemonCacheEvictAll();
    Agni::DaemonConfigureBudget(MakeEnforceConfig(16ULL * k_MiB, 1U, 0U));

    Agni::Digest secret{};
    secret[0] = 0x77U;
    const Fs::path k_SumPath = k_TempFiles.CreateFile("cr230_sum.agnisum");
    const Fs::path k_ReachPath = k_TempFiles.CreateFile("cr230_reach.agnireach");

    // 1. SummaryFile: fixed entry count (1), vary effects / surface deps / inferred views.
    const Agni::SummaryFile k_SmallSum = MakeSummaryFile(1);
    Agni::DaemonStoreSummaryFile(k_SumPath, secret, k_SmallSum);
    const uint64_t k_SmallSumBytes = Agni::DaemonGetBudgetSnapshot().m_RetainedBytes;
    Agni::DaemonCacheEvictAll();

    Agni::SummaryFile largeSum = MakeSummaryFile(1);
    auto& unit = largeSum.m_Units[0];
    for (int i = 0; i < 64; ++i)
    {
        Agni::RecordedEffect fx;
        fx.m_Kind = Agni::SummaryEffect::TypeInstance;
        fx.m_Primary.assign(256, 'p');
        fx.m_Member.assign(256, 'm');
        for (int a = 0; a < 4; ++a)
        {
            fx.m_Args.emplace_back(128, 'a');
        }
        unit.m_Effects.push_back(std::move(fx));
    }
    unit.m_SurfaceDeps.resize(16);
    for (int i = 0; i < 8; ++i)
    {
        Agni::SummaryReceiverView rv;
        rv.m_LinkName.assign(64, 'r');
        rv.m_View.m_Active = true;
        Agni::ReceiverViewEntry rve;
        rve.m_FieldNames.emplace_back(64, 'f');
        rve.m_FieldIndices.resize(8, 1);
        rv.m_View.m_Entries.push_back(std::move(rve));
        unit.m_InferredViews.push_back(std::move(rv));
    }
    Agni::DaemonStoreSummaryFile(k_SumPath, secret, largeSum);
    const uint64_t k_LargeSumBytes = Agni::DaemonGetBudgetSnapshot().m_RetainedBytes;
    constexpr uint64_t k_MinSumDelta =
        64ULL * (256ULL + 256ULL + 4ULL * 128ULL) + 16ULL * sizeof(Agni::SurfaceDependency);
    if (!Require(k_LargeSumBytes > k_SmallSumBytes && (k_LargeSumBytes - k_SmallSumBytes) >= k_MinSumDelta,
                 "CR-230: SummaryFile estimate omitted retained effects/surface deps/views"))
    {
        std::cerr << "  small=" << k_SmallSumBytes << " large=" << k_LargeSumBytes << " minDelta=" << k_MinSumDelta
                  << '\n';
        return false;
    }

    // 2. SummaryReachMap: fixed entry count (1), vary callees & nominal types.
    Agni::DaemonCacheEvictAll();
    Agni::SummaryReachMap smallReach;
    smallReach.m_Units["u"]["f"].m_LinkName = "f";
    smallReach.m_Units["u"]["f"].m_Callees.emplace_back("c");
    Agni::DaemonStoreSummaryReach(k_ReachPath, secret, smallReach);
    const uint64_t k_SmallReachBytes = Agni::DaemonGetBudgetSnapshot().m_RetainedBytes;
    Agni::DaemonCacheEvictAll();

    Agni::SummaryReachMap largeReach;
    auto& reachFn = largeReach.m_Units["u"]["f"];
    reachFn.m_LinkName.assign(128, 'l');
    for (int i = 0; i < 200; ++i)
    {
        reachFn.m_Callees.emplace_back(128, 'c');
    }
    for (int i = 0; i < 100; ++i)
    {
        reachFn.m_NominalTypes.emplace_back(128, 't');
    }
    Agni::DaemonStoreSummaryReach(k_ReachPath, secret, largeReach);
    const uint64_t k_LargeReachBytes = Agni::DaemonGetBudgetSnapshot().m_RetainedBytes;
    constexpr uint64_t k_MinReachDelta = 300ULL * 128ULL;
    return Require(k_LargeReachBytes > k_SmallReachBytes && (k_LargeReachBytes - k_SmallReachBytes) >= k_MinReachDelta,
                   "CR-230: SummaryReachMap estimate omitted retained callees/nominal types");
}

auto TestHighWatermarkAdmission() -> bool
{
    Agni::DaemonCacheEvictAll();
    Agni::DaemonSetRequestCancelled(false);
    const uint64_t k_TargetBytes = 256ULL * k_KiB;
    const auto k_Cfg = MakeEnforceConfig(k_TargetBytes, 1U, 0U);
    Agni::DaemonConfigureBudget(k_Cfg);

    // Seed an entry well under the high watermark (~120 KiB).
    {
        Agni::WarmProgramLease keep;
        keep.m_ContextKey = "hwm-keep";
        keep.m_Generation = 0;
        keep.m_Entry = MakeWarmEntry(keep.m_ContextKey, 112ULL * k_KiB, 'k');
        if (!Require(Agni::DaemonPublishWarmProgram(std::move(keep)), "CR-231: initial seed publish failed"))
        {
            return false;
        }
    }
    const auto k_Before = Agni::DaemonGetBudgetSnapshot();

    // Entry sized between high watermark (90% = 230.4 KiB) and worker target (100% = 256 KiB):
    // must be blocked at admission without evicting the healthy existing entry.
    {
        Agni::WarmProgramLease between;
        between.m_ContextKey = "hwm-between";
        between.m_Generation = 0;
        between.m_Entry = MakeWarmEntry(between.m_ContextKey, 240ULL * k_KiB, 'b');
        const bool k_Admitted = Agni::DaemonPublishWarmProgram(std::move(between));
        if (!Require(!k_Admitted, "CR-231: entry above high watermark must be blocked at admission"))
        {
            return false;
        }
    }
    const auto k_AfterBlock = Agni::DaemonGetBudgetSnapshot();
    if (!Require(k_AfterBlock.m_TotalAdmitBlocked > k_Before.m_TotalAdmitBlocked &&
                     k_AfterBlock.m_TotalEvictions == k_Before.m_TotalEvictions &&
                     k_AfterBlock.m_RetainedBytes <= k_Cfg.m_HighWatermarkBytes,
                 "CR-231: rejecting entry in (high_watermark, target] must not evict existing entries"))
    {
        return false;
    }

    // Confirm existing entry stayed intact.
    auto stillHere = Agni::DaemonTakeWarmProgram("hwm-keep");
    if (!Require(stillHere != nullptr, "CR-231: healthy entry was evicted when rejecting oversize-for-hwm item"))
    {
        return false;
    }
    Agni::DaemonStoreWarmProgram(std::move(stillHere));

    // Add a second entry pushing past high watermark (~120 + ~120 > 230.4 KiB):
    // admission trims BEFORE inserting so the brand-new entry remains cached.
    {
        Agni::WarmProgramLease newer;
        newer.m_ContextKey = "hwm-newer";
        newer.m_Generation = 0;
        newer.m_Entry = MakeWarmEntry(newer.m_ContextKey, 112ULL * k_KiB, 'n');
        if (!Require(Agni::DaemonPublishWarmProgram(std::move(newer)), "CR-231: newer entry publish failed"))
        {
            return false;
        }
    }
    const auto k_AfterNewer = Agni::DaemonGetBudgetSnapshot();
    const bool k_NewerRetained = Agni::DaemonTakeWarmProgram("hwm-newer") != nullptr;
    return Require(k_NewerRetained && k_AfterNewer.m_RetainedBytes <= k_Cfg.m_HighWatermarkBytes,
                   "CR-231: newly admitted entry must remain retained within high watermark");
}

auto TestEffectiveMemoryLimitQuery() -> bool
{
    std::string source;
    const uint64_t k_Limit = Agni::QueryEffectiveMemoryLimitBytes(&source);
    const bool k_KnownSource =
        source == "job_limit" || source == "cgroup_limit" || source == "os_phys" || source == "unknown";
    if (!Require(k_KnownSource && (k_Limit == 0 || source != "unknown"),
                 "CR-232: QueryEffectiveMemoryLimitBytes returned invalid source"))
    {
        return false;
    }
    const auto k_Cfg = Agni::ResolveDaemonBudgetConfig("workstation", std::nullopt, 1U);
    if (!Require(k_Cfg.m_OsMemoryLimitBytes == k_Limit,
                 "CR-232: ResolveDaemonBudgetConfig did not reuse QueryEffectiveMemoryLimitBytes"))
    {
        return false;
    }

    // Fixture cgroup trees: v2 unlimited, v2 parent-limited, v2 child-tighter, v1 nested + sentinel,
    // hybrid v1+v2, traversal (".."), deleted suffix, and missing /proc/self/cgroup root fallback.
    const TempSummaryFiles k_TempFiles;
    const Fs::path k_Root = k_TempFiles.CreateFile("cg_anchor").parent_path() / "cg";
    const auto k_WriteFile = [](const Fs::path& p, std::string_view text)
    {
        std::error_code ec;
        Fs::create_directories(p.parent_path(), ec);
        std::ofstream out(p, std::ios::binary);
        out << text;
        out.flush();
    };
    const Fs::path k_Proc = k_Root / "proc_cgroup";

    // 1. v2 unlimited -> nullopt (host fallback).
    k_WriteFile(k_Root / "v2_unlim" / "memory.max", "max\n");
    k_WriteFile(k_Root / "v2_unlim" / "a" / "b" / "memory.max", "max\n");
    k_WriteFile(k_Proc, "0::/a/b\n");
    if (!Require(!Agni::DaemonInternal::ResolveEffectiveCgroupLimitBytes(k_Proc, k_Root / "v2_unlim").has_value(),
                 "CR-232: unlimited v2 cgroup must return nullopt"))
    {
        return false;
    }

    // 2. v2 nested: parent limit tighter than unlimited child.
    k_WriteFile(k_Root / "v2_parent" / "memory.max", "max\n");
    k_WriteFile(k_Root / "v2_parent" / "slice" / "memory.max", "536870912\n");
    k_WriteFile(k_Root / "v2_parent" / "slice" / "svc" / "memory.max", "max\n");
    k_WriteFile(k_Proc, "0::/slice/svc\n");
    const auto k_ParentLim = Agni::DaemonInternal::ResolveEffectiveCgroupLimitBytes(k_Proc, k_Root / "v2_parent");
    if (!Require(k_ParentLim.has_value() && *k_ParentLim == 536870912ULL,
                 "CR-232: v2 nested cgroup missed parent limit"))
    {
        return false;
    }

    // 3. v2 nested with deleted suffix: child limit tighter than parent.
    k_WriteFile(k_Root / "v2_parent" / "slice" / "svc" / "memory.max", "268435456\n");
    k_WriteFile(k_Proc, "0::/slice/svc (deleted)\n");
    const auto k_ChildLim = Agni::DaemonInternal::ResolveEffectiveCgroupLimitBytes(k_Proc, k_Root / "v2_parent");
    if (!Require(k_ChildLim.has_value() && *k_ChildLim == 268435456ULL,
                 "CR-232: v2 nested cgroup missed tighter child limit"))
    {
        return false;
    }

    // 4. v1 memory controller nested + PAGE_COUNTER_MAX sentinel ignored.
    k_WriteFile(k_Root / "v1" / "memory" / "memory.limit_in_bytes", "9223372036854771712\n");
    k_WriteFile(k_Root / "v1" / "memory" / "pod" / "memory.limit_in_bytes", "402653184\n");
    k_WriteFile(k_Root / "v1" / "memory" / "pod" / "c" / "memory.limit_in_bytes", "9223372036854771712\n");
    k_WriteFile(k_Proc, "4:cpu,memory:/pod/c\n");
    const auto k_V1Lim = Agni::DaemonInternal::ResolveEffectiveCgroupLimitBytes(k_Proc, k_Root / "v1");
    if (!Require(k_V1Lim.has_value() && *k_V1Lim == 402653184ULL,
                 "CR-232: v1 nested memory cgroup missed parent limit"))
    {
        return false;
    }

    // 5. Hybrid v1 + v2: picks minimum finite limit.
    k_WriteFile(k_Root / "hybrid" / "unified" / "grp" / "memory.max", "300000000\n");
    k_WriteFile(k_Root / "hybrid" / "memory" / "grp" / "memory.limit_in_bytes", "200000000\n");
    k_WriteFile(k_Proc, "0::/grp\n3:memory:/grp\n");
    const auto k_HybridLim = Agni::DaemonInternal::ResolveEffectiveCgroupLimitBytes(k_Proc, k_Root / "hybrid");
    if (!Require(k_HybridLim.has_value() && *k_HybridLim == 200000000ULL,
                 "CR-232: hybrid cgroup did not pick minimum finite limit"))
    {
        return false;
    }

    // 6. Path traversal ("..") rejected.
    k_WriteFile(k_Root / "escape" / "memory.max", "123456\n");
    k_WriteFile(k_Proc, "0::/slice/../../escape\n");
    if (!Require(!Agni::DaemonInternal::ResolveEffectiveCgroupLimitBytes(k_Proc, k_Root / "trav" / "sub").has_value(),
                 "CR-232: cgroup path traversal must be rejected"))
    {
        return false;
    }

    // 7. Missing /proc/self/cgroup falls back to mount roots.
    k_WriteFile(k_Root / "fallback" / "memory.max", "134217728\n");
    const auto k_FallbackLim =
        Agni::DaemonInternal::ResolveEffectiveCgroupLimitBytes(k_Root / "missing_proc", k_Root / "fallback");
    return Require(k_FallbackLim.has_value() && *k_FallbackLim == 134217728ULL,
                   "CR-232: missing /proc/self/cgroup must fall back to root");
}

auto TestRpcControlDeadlines() -> bool
{
    using Agni::DaemonFrame;
    using Agni::DaemonMsgType;
    using Agni::EncodeDaemonFrame;
    using Agni::EncodeStopResp;
    using Agni::DaemonInternal::SendRpc;

    const auto k_StatusReq = EncodeDaemonFrame(DaemonMsgType::StatusReq, {});
    const auto k_StopReq = EncodeDaemonFrame(DaemonMsgType::StopReq, {});
    if (!k_StatusReq.has_value() || !k_StopReq.has_value())
    {
        Fail("CR-237: failed to encode control requests");
        return false;
    }

#ifdef _WIN32
    const std::wstring k_PipeName = L"\\\\.\\pipe\\agni-cr237-test-" + std::to_wstring(GetCurrentProcessId()) + L"-" +
                                    std::to_wstring(std::chrono::steady_clock::now().time_since_epoch().count());
    const std::string k_Addr = Agni::DaemonInternal::Utf16ToUtf8(k_PipeName);
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (!Require(Agni::DaemonInternal::BuildOwnerOnlySd(sd), "CR-237: BuildOwnerOnlySd failed"))
    {
        return false;
    }
    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.lpSecurityDescriptor = sd;
    sa.bInheritHandle = FALSE;
    HANDLE pipe = CreateNamedPipeW(k_PipeName.c_str(), PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED,
                                   PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS, 2,
                                   4096, 4096, 0, &sa);
    LocalFree(sd);
    if (!Require(pipe != INVALID_HANDLE_VALUE, "CR-237: CreateNamedPipeW failed"))
    {
        return false;
    }
    std::atomic<bool> stopServer{false};
    std::array<std::atomic<bool>, 2> releaseStall{{false, false}};
    std::thread server(
        [&]()
        {
            for (int iter = 0; iter < 3 && !stopServer.load(std::memory_order_acquire); ++iter)
            {
                HANDLE ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
                if (!ev)
                {
                    return;
                }
                OVERLAPPED ov{};
                ov.hEvent = ev;
                BOOL connected = ConnectNamedPipe(pipe, &ov);
                if (!connected)
                {
                    const DWORD k_Err = GetLastError();
                    if (k_Err == ERROR_PIPE_CONNECTED)
                    {
                        connected = TRUE;
                    }
                    else if (k_Err == ERROR_IO_PENDING)
                    {
                        while (!stopServer.load(std::memory_order_acquire))
                        {
                            if (WaitForSingleObject(ev, 50) == WAIT_OBJECT_0)
                            {
                                DWORD dummy = 0;
                                connected = GetOverlappedResult(pipe, &ov, &dummy, FALSE);
                                break;
                            }
                        }
                        if (!connected)
                        {
                            CancelIoEx(pipe, &ov);
                            DWORD dummy = 0;
                            (void)GetOverlappedResult(pipe, &ov, &dummy, TRUE);
                        }
                    }
                }
                CloseHandle(ev);
                if (connected)
                {
                    DaemonFrame req;
                    if (iter < 2)
                    {
                        // Accept and deliberately withhold response until client times out.
                        (void)Agni::DaemonInternal::ReadFrameFromPipeOverlapped(pipe, req, 2000);
                        const auto k_Deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(5000);
                        while (!stopServer.load(std::memory_order_acquire) &&
                               !releaseStall[static_cast<size_t>(iter)].load(std::memory_order_acquire) &&
                               std::chrono::steady_clock::now() < k_Deadline)
                        {
                            std::this_thread::sleep_for(std::chrono::milliseconds(10));
                        }
                    }
                    else
                    {
                        // Third request: healthy StopResp.
                        if (Agni::DaemonInternal::ReadFrameFromPipeOverlapped(pipe, req, 2000))
                        {
                            if (const auto k_Body = EncodeStopResp(true))
                            {
                                if (const auto k_Frame = EncodeDaemonFrame(DaemonMsgType::StopResp, *k_Body))
                                {
                                    (void)Agni::DaemonInternal::PipeWriteExactOverlapped(pipe, k_Frame->data(),
                                                                                         k_Frame->size(), 2000);
                                    (void)FlushFileBuffers(pipe);
                                }
                            }
                        }
                    }
                    DisconnectNamedPipe(pipe);
                }
            }
        });

    bool ok = true;
    for (int i = 0; i < 2; ++i)
    {
        DaemonFrame resp;
        bool notFound = false;
        const std::string& req = (i == 0) ? *k_StatusReq : *k_StopReq;
        const auto k_Start = std::chrono::steady_clock::now();
        const bool k_Got = SendRpc(k_Addr, req, resp, Agni::k_DaemonConnectTimeoutMs, notFound);
        const auto k_ElapsedMs =
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - k_Start).count();
        releaseStall[static_cast<size_t>(i)].store(true, std::memory_order_release);
        if (!Require(!k_Got && !notFound && k_ElapsedMs < 4000,
                     "CR-237/CR-225: stalled Windows control RPC did not time out promptly"))
        {
            std::cerr << "  iter=" << i << " got=" << k_Got << " notFound=" << notFound << " elapsedMs=" << k_ElapsedMs
                      << '\n';
            ok = false;
            break;
        }
    }
    if (ok)
    {
        DaemonFrame resp;
        bool notFound = false;
        bool got = false;
        for (int attempt = 0; attempt < 20 && !got; ++attempt)
        {
            got = SendRpc(k_Addr, *k_StopReq, resp, Agni::k_DaemonConnectTimeoutMs, notFound);
            if (!got)
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
        }
        ok = Require(got && resp.m_Type == DaemonMsgType::StopResp,
                     "CR-237/CR-225: subsequent healthy Windows control RPC failed");
    }
    stopServer.store(true, std::memory_order_release);
    server.join();
    CloseHandle(pipe);
    return ok;
#else
    const TempSummaryFiles k_TempFiles;
    const Fs::path k_SockDir = k_TempFiles.CreateFile("sock_anchor").parent_path() / "sock";
    if (!Require(Agni::DaemonInternal::EnsureSecureSocketDir(k_SockDir), "CR-237: EnsureSecureSocketDir failed"))
    {
        return false;
    }
    const std::string k_SockPath = (k_SockDir / "cr237.sock").string();
    const int k_ListenFd = ::socket(AF_UNIX, SOCK_STREAM, 0);
    if (!Require(k_ListenFd >= 0, "CR-237: socket() failed"))
    {
        return false;
    }
    struct sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    if (!Require(k_SockPath.size() < sizeof(addr.sun_path), "CR-237: socket path too long"))
    {
        ::close(k_ListenFd);
        return false;
    }
    std::memcpy(addr.sun_path, k_SockPath.data(), k_SockPath.size() + 1);
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
    if (!Require(::bind(k_ListenFd, reinterpret_cast<const struct sockaddr*>(&addr), sizeof(addr)) == 0 &&
                     ::chmod(k_SockPath.c_str(), 0600U) == 0 && ::listen(k_ListenFd, 4) == 0,
                 "CR-237: bind/listen failed"))
    {
        ::close(k_ListenFd);
        return false;
    }

    std::atomic<bool> stopServer{false};
    std::array<std::atomic<bool>, 2> releaseStall{{false, false}};
    std::thread server(
        [&]()
        {
            for (int iter = 0; iter < 3 && !stopServer.load(std::memory_order_acquire); ++iter)
            {
                int clientFd = -1;
                while (!stopServer.load(std::memory_order_acquire))
                {
                    struct pollfd pfd{};
                    pfd.fd = k_ListenFd;
                    pfd.events = POLLIN;
                    const int k_Prc = ::poll(&pfd, 1, 50);
                    if (k_Prc < 0)
                    {
                        if (errno == EINTR)
                        {
                            continue;
                        }
                        break;
                    }
                    if (k_Prc == 0)
                    {
                        continue;
                    }
                    clientFd = ::accept(k_ListenFd, nullptr, nullptr);
                    break;
                }
                if (clientFd < 0)
                {
                    break;
                }
                DaemonFrame req;
                if (iter < 2)
                {
                    (void)Agni::DaemonInternal::ReadFrameFromFd(clientFd, req, 2000);
                    const auto k_Deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(5000);
                    while (!stopServer.load(std::memory_order_acquire) &&
                           !releaseStall[static_cast<size_t>(iter)].load(std::memory_order_acquire) &&
                           std::chrono::steady_clock::now() < k_Deadline)
                    {
                        std::this_thread::sleep_for(std::chrono::milliseconds(10));
                    }
                }
                else
                {
                    if (Agni::DaemonInternal::ReadFrameFromFd(clientFd, req, 2000))
                    {
                        if (const auto k_Body = EncodeStopResp(true))
                        {
                            if (const auto k_Frame = EncodeDaemonFrame(DaemonMsgType::StopResp, *k_Body))
                            {
                                (void)Agni::DaemonInternal::FdWriteExact(clientFd, k_Frame->data(), k_Frame->size(),
                                                                         2000);
                            }
                        }
                    }
                }
                ::close(clientFd);
            }
        });

    bool ok = true;
    for (int i = 0; i < 2; ++i)
    {
        DaemonFrame resp;
        bool notFound = false;
        const std::string& req = (i == 0) ? *k_StatusReq : *k_StopReq;
        const auto k_Start = std::chrono::steady_clock::now();
        const bool k_Got = SendRpc(k_SockPath, req, resp, Agni::k_DaemonConnectTimeoutMs, notFound);
        const auto k_ElapsedMs =
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - k_Start).count();
        releaseStall[static_cast<size_t>(i)].store(true, std::memory_order_release);
        if (!Require(!k_Got && !notFound && k_ElapsedMs < 4000,
                     "CR-237/CR-225: stalled POSIX control RPC did not time out promptly"))
        {
            ok = false;
            break;
        }
    }
    if (ok)
    {
        DaemonFrame resp;
        bool notFound = false;
        const bool k_Got = SendRpc(k_SockPath, *k_StopReq, resp, Agni::k_DaemonConnectTimeoutMs, notFound);
        ok = Require(k_Got && resp.m_Type == DaemonMsgType::StopResp,
                     "CR-237/CR-225: subsequent healthy POSIX control RPC failed");
    }
    stopServer.store(true, std::memory_order_release);
    server.join();
    ::close(k_ListenFd);
    ::unlink(k_SockPath.c_str());
    return ok;
#endif
}

#ifndef _WIN32
auto TestPosixTransportAndInheritedFds() -> bool
{
    // CR-228: Nonblocking FdWriteExact must enforce deadline on an idle reader and recover on a healthy write.
    int pair[2] = {-1, -1};
    if (!Require(::socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0, "CR-228: socketpair failed"))
    {
        return false;
    }
    const int k_SmallBuf = 4096;
    (void)::setsockopt(pair[0], SOL_SOCKET, SO_SNDBUF, &k_SmallBuf, sizeof(k_SmallBuf));
    (void)::setsockopt(pair[1], SOL_SOCKET, SO_RCVBUF, &k_SmallBuf, sizeof(k_SmallBuf));
    const std::string k_Payload(4U * k_MiB, 'W');
    const auto k_WriteStart = std::chrono::steady_clock::now();
    const bool k_TimedOutWrite = Agni::DaemonInternal::FdWriteExact(pair[0], k_Payload.data(), k_Payload.size(), 150);
    const auto k_WriteElapsedMs =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - k_WriteStart).count();
    ::close(pair[0]);
    ::close(pair[1]);
    if (!Require(!k_TimedOutWrite && k_WriteElapsedMs < 2000,
                 "CR-228: FdWriteExact did not enforce write deadline on idle reader"))
    {
        return false;
    }

    // Subsequent healthy transfer on a fresh socketpair succeeds.
    if (!Require(::socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0, "CR-228: healthy socketpair failed"))
    {
        return false;
    }
    const std::string k_Msg = "healthy-write-payload";
    std::string received(k_Msg.size(), '\0');
    const bool k_HealthyWrite = Agni::DaemonInternal::FdWriteExact(pair[0], k_Msg.data(), k_Msg.size(), 500);
    const bool k_HealthyRead =
        k_HealthyWrite && Agni::DaemonInternal::FdReadExact(pair[1], received.data(), received.size(), 500);
    ::close(pair[0]);
    ::close(pair[1]);
    if (!Require(k_HealthyWrite && k_HealthyRead && received == k_Msg, "CR-228: healthy write/read failed"))
    {
        return false;
    }

    // CR-227: Nonblocking connect with bounded deadline when backlog is full.
    const TempSummaryFiles k_TempFiles;
    const Fs::path k_SockDir = k_TempFiles.CreateFile("c227_anchor").parent_path() / "s227";
    if (!Require(Agni::DaemonInternal::EnsureSecureSocketDir(k_SockDir), "CR-227: EnsureSecureSocketDir failed"))
    {
        return false;
    }
    const std::string k_SockPath = (k_SockDir / "backlog.sock").string();
    const int k_ListenFd = ::socket(AF_UNIX, SOCK_STREAM, 0);
    struct sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    if (!Require(k_ListenFd >= 0 && k_SockPath.size() < sizeof(addr.sun_path), "CR-227: listen socket failed"))
    {
        if (k_ListenFd >= 0)
        {
            ::close(k_ListenFd);
        }
        return false;
    }
    std::memcpy(addr.sun_path, k_SockPath.data(), k_SockPath.size() + 1);
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
    if (!Require(::bind(k_ListenFd, reinterpret_cast<const struct sockaddr*>(&addr), sizeof(addr)) == 0 &&
                     ::listen(k_ListenFd, 1) == 0,
                 "CR-227: bind/listen failed"))
    {
        ::close(k_ListenFd);
        return false;
    }
    std::vector<int> fillers;
    for (int i = 0; i < 64; ++i)
    {
        bool notFound = false;
        const int k_Fd = Agni::DaemonInternal::ConnectPosixSocket(k_SockPath, 50, notFound);
        if (k_Fd < 0)
        {
            break;
        }
        fillers.push_back(k_Fd);
    }
    bool notFound = false;
    const auto k_ConnStart = std::chrono::steady_clock::now();
    const int k_BlockedFd = Agni::DaemonInternal::ConnectPosixSocket(k_SockPath, 120, notFound);
    const auto k_ConnElapsedMs =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - k_ConnStart).count();
    for (const int k_Fd : fillers)
    {
        ::close(k_Fd);
    }
    if (k_BlockedFd >= 0)
    {
        ::close(k_BlockedFd);
    }
    ::close(k_ListenFd);
    ::unlink(k_SockPath.c_str());
    if (!Require(k_BlockedFd < 0 && k_ConnElapsedMs < 2000, "CR-227: ConnectPosixSocket exceeded deadline"))
    {
        return false;
    }

    // CR-229: DaemonCloseInheritedFds closes descriptors both below and above 4095 while keeping 0..2 open.
    const pid_t k_Pid = ::fork();
    if (!Require(k_Pid >= 0, "CR-229: fork failed"))
    {
        return false;
    }
    if (k_Pid == 0)
    {
        int pfd[2] = {-1, -1};
        if (::pipe(pfd) != 0)
        {
            ::_exit(10);
        }
        const int k_LowFd = 42;
        if (::dup2(pfd[1], k_LowFd) != k_LowFd)
        {
            ::_exit(11);
        }
        struct rlimit rl{};
        int highFd = -1;
        if (::getrlimit(RLIMIT_NOFILE, &rl) == 0)
        {
            if (rl.rlim_cur != RLIM_INFINITY && rl.rlim_cur <= 4200 &&
                (rl.rlim_max == RLIM_INFINITY || rl.rlim_max > 4200))
            {
                rl.rlim_cur = 4300;
                (void)::setrlimit(RLIMIT_NOFILE, &rl);
            }
            if (rl.rlim_cur == RLIM_INFINITY || rl.rlim_cur > 4200)
            {
                highFd = 4200;
                if (::dup2(pfd[1], highFd) != highFd)
                {
                    ::_exit(12);
                }
            }
        }
        Agni::DaemonCloseInheritedFds();
        if (::fcntl(0, F_GETFD) < 0 || ::fcntl(1, F_GETFD) < 0 || ::fcntl(2, F_GETFD) < 0)
        {
            ::_exit(13);
        }
        if (::fcntl(k_LowFd, F_GETFD) != -1 || errno != EBADF)
        {
            ::_exit(14);
        }
        if (highFd >= 0 && (::fcntl(highFd, F_GETFD) != -1 || errno != EBADF))
        {
            ::_exit(15);
        }
        if (::fcntl(pfd[0], F_GETFD) != -1 || errno != EBADF || ::fcntl(pfd[1], F_GETFD) != -1 || errno != EBADF)
        {
            ::_exit(16);
        }
        ::_exit(0);
    }
    int status = 0;
    while (::waitpid(k_Pid, &status, 0) < 0 && errno == EINTR)
    {
    }
    return Require(WIFEXITED(status) && WEXITSTATUS(status) == 0,
                   "CR-229: DaemonCloseInheritedFds leaked descriptors or closed stdio");
}
#endif

} // namespace

auto main() -> int
{
    Agni::DaemonSetServerProcess(true);
    Agni::DaemonCacheEvictAll();

#ifndef _WIN32
    const bool k_PlatformOk = TestPosixTransportAndInheritedFds();
#else
    const bool k_PlatformOk = true;
#endif
    const bool k_Ok = TestParseDaemonBudgetSize() && TestProfilesAndConfigResolution() && TestSegmentedLru() &&
                      TestPressureTrimAndOversizeBlock() && TestModesAndOwnerDisable() &&
                      TestGenerationLeasesAndStalePublish() && TestPinReleaseAndCancellation() &&
                      TestSummaryAndReachSizeEstimates() && TestHighWatermarkAdmission() &&
                      TestEffectiveMemoryLimitQuery() && TestRpcControlDeadlines() && k_PlatformOk;

    Agni::DaemonSetRequestCancelled(false);
    Agni::DaemonClearTransientBytes();
    Agni::DaemonCacheEvictAll();
    Agni::DaemonSetServerProcess(false);
    return k_Ok ? 0 : 1;
}
