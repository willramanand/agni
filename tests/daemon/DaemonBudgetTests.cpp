#include "daemon/DaemonBudget.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <process.h>
#else
#include <unistd.h>
#endif

#include "base/Digest.hpp"
#include "Daemon.hpp"
#include "daemon/DaemonCache.hpp"
#include "daemon/Lru.hpp"
#include "daemon/MetadataCache.hpp"
#include "daemon/WarmProgram.hpp"
#include "model/BodySummary.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"
#include "platform/Environment.hpp"
#include "source/SourceFile.hpp"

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

} // namespace

auto main() -> int
{
    Agni::DaemonSetServerProcess(true);
    Agni::DaemonCacheEvictAll();

    const bool k_Ok = TestParseDaemonBudgetSize() && TestProfilesAndConfigResolution() && TestSegmentedLru() &&
                      TestPressureTrimAndOversizeBlock() && TestModesAndOwnerDisable() &&
                      TestGenerationLeasesAndStalePublish() && TestPinReleaseAndCancellation();

    Agni::DaemonSetRequestCancelled(false);
    Agni::DaemonClearTransientBytes();
    Agni::DaemonCacheEvictAll();
    Agni::DaemonSetServerProcess(false);
    return k_Ok ? 0 : 1;
}
