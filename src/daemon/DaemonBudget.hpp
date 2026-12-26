#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace Agni
{

enum class DaemonBudgetProfile : uint8_t
{
    Low = 0,         // 512 MiB
    Balanced = 1,    // 2 GiB (default)
    Performance = 2, // 4 GiB
    Workstation = 3, // 8 GiB
    Explicit = 4,    // user-defined bytes
};

enum class DaemonBudgetMode : uint8_t
{
    Enforce = 0,    // enforce 90%->75% trim + 100% admission cap (default)
    Accounting = 1, // account bytes & counters only, no trim/cap enforcement
    Off = 2,        // block new retention admissions
};

enum class DaemonCacheOwner : uint8_t
{
    Sources = 0,
    StatIndex = 1,
    Summaries = 2,
    Programs = 3,
    Snapshots = 4,
    Targets = 5,
    Count = 6,
};

struct DaemonBudgetConfig
{
    DaemonBudgetProfile m_Profile = DaemonBudgetProfile::Balanced;
    DaemonBudgetMode m_Mode = DaemonBudgetMode::Enforce;
    std::string m_ProfileName = "balanced";
    std::string m_Source = "default";
    uint64_t m_CombinedTargetBytes = uint64_t{2048} << 20U;
    uint64_t m_WorkerTargetBytes = uint64_t{512} << 20U;
    uint64_t m_HighWatermarkBytes = 0; // 90% of m_WorkerTargetBytes
    uint64_t m_LowWatermarkBytes = 0;  // 75% of m_WorkerTargetBytes
    uint64_t m_OsMemoryLimitBytes = 0; // detected OS/cgroup/job limit, 0 if unknown
    uint32_t m_MaxWorkers = 4;
    uint8_t m_DisabledOwnersMask = 0; // bitmask of (1U << static_cast<uint8_t>(owner))

    [[nodiscard]]
    auto IsOwnerDisabled(DaemonCacheOwner owner) const noexcept -> bool
    {
        const auto k_Bit = static_cast<uint8_t>(owner);
        return k_Bit < 8 && (m_DisabledOwnersMask & static_cast<uint8_t>(1U << k_Bit)) != 0;
    }
};

struct DaemonOwnerUsage
{
    uint64_t m_Entries = 0;
    uint64_t m_RetainedBytes = 0;
    uint64_t m_Admissions = 0;
    uint64_t m_Promotions = 0;
    uint64_t m_Reuses = 0;
    uint64_t m_Evictions = 0;
    uint64_t m_AdmitBlocked = 0;
    uint64_t m_BytesEvicted = 0;
    uint64_t m_BytesSaved = 0;
};

struct DaemonBudgetSnapshot
{
    DaemonBudgetConfig m_Config;
    std::array<DaemonOwnerUsage, static_cast<size_t>(DaemonCacheOwner::Count)> m_Owners{};
    uint64_t m_RetainedBytes = 0;
    uint64_t m_PinnedBytes = 0;
    uint64_t m_PinnedCount = 0;
    uint64_t m_TransientBytes = 0;
    uint64_t m_PeakTransientBytes = 0;
    uint64_t m_ObservedRssBytes = 0;
    uint64_t m_Trims = 0;
    uint64_t m_StalePublishSuppressed = 0;
    uint64_t m_Cancellations = 0;
    uint64_t m_TotalAdmissions = 0;
    uint64_t m_TotalPromotions = 0;
    uint64_t m_TotalReuses = 0;
    uint64_t m_TotalEvictions = 0;
    uint64_t m_TotalAdmitBlocked = 0;
    uint64_t m_TotalBytesEvicted = 0;
    uint64_t m_TotalBytesSaved = 0;
};

inline constexpr uint64_t k_DaemonBudgetMinBytes = uint64_t{64} << 10U; // 64 KiB (allows tight unit/stress test caps)
inline constexpr uint64_t k_DaemonBudgetMaxBytes = uint64_t{64} << 30U; // 64 GiB

auto ParseDaemonBudgetSize(std::string_view text) -> std::optional<uint64_t>;
auto ParseDaemonBudgetProfile(std::string_view text) -> std::optional<DaemonBudgetProfile>;
auto ParseDaemonBudgetMode(std::string_view text) -> std::optional<DaemonBudgetMode>;
auto DaemonBudgetProfileName(DaemonBudgetProfile profile) noexcept -> std::string_view;
auto DaemonBudgetModeName(DaemonBudgetMode mode) noexcept -> std::string_view;
auto DaemonCacheOwnerName(DaemonCacheOwner owner) noexcept -> std::string_view;
auto ParseDaemonDisabledOwnersMask(std::string_view csv) -> uint8_t;
auto QueryEffectiveMemoryLimitBytes(std::string* sourceOut = nullptr) -> uint64_t;
auto ResolveDaemonBudgetConfig(std::optional<std::string_view> profileOverride = std::nullopt,
                               std::optional<uint64_t> explicitBytesOverride = std::nullopt,
                               std::optional<uint32_t> maxWorkersOverride = std::nullopt) -> DaemonBudgetConfig;
auto FormatDaemonBudgetSummaryJson(const DaemonBudgetSnapshot& snap) -> std::string;

} // namespace Agni
