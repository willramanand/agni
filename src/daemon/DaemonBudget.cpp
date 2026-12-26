#include "daemon/DaemonBudget.hpp"

#include "Daemon.hpp"
#include "platform/Environment.hpp"
#include "support/json_escape/JsonEscape.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <optional>
#include <string>
#include <string_view>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace Agni
{
namespace
{

auto IsAsciiSpace(char ch) noexcept -> bool
{
    return ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n' || ch == '\f' || ch == '\v';
}

auto TrimAscii(std::string_view text) noexcept -> std::string_view
{
    size_t start = 0;
    while (start < text.size() && IsAsciiSpace(text[start]))
    {
        ++start;
    }
    size_t end = text.size();
    while (end > start && IsAsciiSpace(text[end - 1]))
    {
        --end;
    }
    return text.substr(start, end - start);
}

auto ToLowerAscii(std::string_view text) -> std::string
{
    std::string out;
    out.reserve(text.size());
    for (const char k_Ch : text)
    {
        if (k_Ch >= 'A' && k_Ch <= 'Z')
        {
            out.push_back(static_cast<char>(k_Ch + ('a' - 'A')));
        }
        else
        {
            out.push_back(k_Ch);
        }
    }
    return out;
}

auto ProfileBytes(DaemonBudgetProfile profile) noexcept -> uint64_t
{
    switch (profile)
    {
    case DaemonBudgetProfile::Low:
        return uint64_t{512} << 20U;
    case DaemonBudgetProfile::Balanced:
        return uint64_t{2048} << 20U;
    case DaemonBudgetProfile::Performance:
        return uint64_t{4096} << 20U;
    case DaemonBudgetProfile::Workstation:
        return uint64_t{8192} << 20U;
    case DaemonBudgetProfile::Explicit:
        return uint64_t{2048} << 20U;
    }
    return uint64_t{2048} << 20U;
}

auto OwnerBit(DaemonCacheOwner owner) noexcept -> uint8_t
{
    return static_cast<uint8_t>(1U << static_cast<uint8_t>(owner));
}

auto ReadEnvOptional(const char* name) -> std::optional<std::string>
{
    const auto k_Result = TryEnvironmentValue(name);
    if (!k_Result.has_value() || !k_Result->has_value())
    {
        return std::nullopt;
    }
    return **k_Result;
}

auto MulFractionFloor(uint64_t value, uint64_t numerator, uint64_t denominator) noexcept -> uint64_t
{
    return (value / denominator) * numerator + ((value % denominator) * numerator) / denominator;
}

void AppendUint64(std::string& out, uint64_t value)
{
    out += std::to_string(value);
}

void AppendJsonFieldKey(std::string& out, std::string_view key, bool& first)
{
    if (!first)
    {
        out.push_back(',');
    }
    first = false;
    Support::AppendJsonString(out, key);
    out.push_back(':');
}

void AppendJsonUintField(std::string& out, std::string_view key, uint64_t value, bool& first)
{
    AppendJsonFieldKey(out, key, first);
    AppendUint64(out, value);
}

void AppendJsonStringField(std::string& out, std::string_view key, std::string_view value, bool& first)
{
    AppendJsonFieldKey(out, key, first);
    Support::AppendJsonString(out, value);
}

#if defined(__linux__)
auto ReadPositiveUint64File(const char* path) -> std::optional<uint64_t>
{
    std::FILE* file = std::fopen(path, "r");
    if (file == nullptr)
    {
        return std::nullopt;
    }
    char buffer[128]{};
    const char* line = std::fgets(buffer, static_cast<int>(sizeof(buffer)), file);
    (void)std::fclose(file);
    if (line == nullptr)
    {
        return std::nullopt;
    }
    const std::string_view k_Trimmed = TrimAscii(std::string_view(line));
    if (k_Trimmed.empty() || k_Trimmed == "max")
    {
        return std::nullopt;
    }
    uint64_t value = 0;
    for (const char k_Ch : k_Trimmed)
    {
        if (k_Ch < '0' || k_Ch > '9')
        {
            return std::nullopt;
        }
        const auto k_Digit = static_cast<uint64_t>(k_Ch - '0');
        if (value > (std::numeric_limits<uint64_t>::max() - k_Digit) / 10ULL)
        {
            return std::nullopt;
        }
        value = value * 10ULL + k_Digit;
    }
    return value > 0 ? std::optional<uint64_t>(value) : std::nullopt;
}
#endif

#ifndef _WIN32
auto QueryPosixPhysicalMemoryBytes() noexcept -> uint64_t
{
#if defined(_SC_PHYS_PAGES) && defined(_SC_PAGESIZE)
    const long k_Pages = sysconf(_SC_PHYS_PAGES);
    const long k_PageSize = sysconf(_SC_PAGESIZE);
    if (k_Pages <= 0 || k_PageSize <= 0)
    {
        return 0;
    }
    const auto k_UPages = static_cast<uint64_t>(k_Pages);
    const auto k_UPageSize = static_cast<uint64_t>(k_PageSize);
    if (k_UPages > std::numeric_limits<uint64_t>::max() / k_UPageSize)
    {
        return 0;
    }
    return k_UPages * k_UPageSize;
#else
    return 0;
#endif
}
#endif

} // namespace

auto ParseDaemonBudgetSize(std::string_view text) -> std::optional<uint64_t>
{
    const std::string_view k_Trimmed = TrimAscii(text);
    if (k_Trimmed.empty())
    {
        return std::nullopt;
    }

    size_t idx = 0;
    uint64_t value = 0;
    while (idx < k_Trimmed.size() && k_Trimmed[idx] >= '0' && k_Trimmed[idx] <= '9')
    {
        const auto k_Digit = static_cast<uint64_t>(k_Trimmed[idx] - '0');
        if (value > (std::numeric_limits<uint64_t>::max() - k_Digit) / 10ULL)
        {
            return std::nullopt;
        }
        value = value * 10ULL + k_Digit;
        ++idx;
    }
    if (idx == 0 || value == 0)
    {
        return std::nullopt;
    }

    const std::string k_Suffix = ToLowerAscii(k_Trimmed.substr(idx));
    uint64_t multiplier = 1ULL;
    if (k_Suffix.empty() || k_Suffix == "b")
    {
        multiplier = 1ULL;
    }
    else if (k_Suffix == "k" || k_Suffix == "kb" || k_Suffix == "kib")
    {
        multiplier = uint64_t{1} << 10U;
    }
    else if (k_Suffix == "m" || k_Suffix == "mb" || k_Suffix == "mib")
    {
        multiplier = uint64_t{1} << 20U;
    }
    else if (k_Suffix == "g" || k_Suffix == "gb" || k_Suffix == "gib")
    {
        multiplier = uint64_t{1} << 30U;
    }
    else
    {
        return std::nullopt;
    }

    if (value > std::numeric_limits<uint64_t>::max() / multiplier)
    {
        return std::nullopt;
    }
    const uint64_t k_Bytes = value * multiplier;
    if (k_Bytes < k_DaemonBudgetMinBytes || k_Bytes > k_DaemonBudgetMaxBytes)
    {
        return std::nullopt;
    }
    return k_Bytes;
}

auto ParseDaemonBudgetProfile(std::string_view text) -> std::optional<DaemonBudgetProfile>
{
    const std::string k_Lower = ToLowerAscii(TrimAscii(text));
    if (k_Lower == "low")
    {
        return DaemonBudgetProfile::Low;
    }
    if (k_Lower == "balanced")
    {
        return DaemonBudgetProfile::Balanced;
    }
    if (k_Lower == "performance")
    {
        return DaemonBudgetProfile::Performance;
    }
    if (k_Lower == "workstation")
    {
        return DaemonBudgetProfile::Workstation;
    }
    return std::nullopt;
}

auto ParseDaemonBudgetMode(std::string_view text) -> std::optional<DaemonBudgetMode>
{
    const std::string k_Lower = ToLowerAscii(TrimAscii(text));
    if (k_Lower == "enforce")
    {
        return DaemonBudgetMode::Enforce;
    }
    if (k_Lower == "accounting")
    {
        return DaemonBudgetMode::Accounting;
    }
    if (k_Lower == "off")
    {
        return DaemonBudgetMode::Off;
    }
    return std::nullopt;
}

auto DaemonBudgetProfileName(DaemonBudgetProfile profile) noexcept -> std::string_view
{
    switch (profile)
    {
    case DaemonBudgetProfile::Low:
        return "low";
    case DaemonBudgetProfile::Balanced:
        return "balanced";
    case DaemonBudgetProfile::Performance:
        return "performance";
    case DaemonBudgetProfile::Workstation:
        return "workstation";
    case DaemonBudgetProfile::Explicit:
        return "explicit";
    }
    return "balanced";
}

auto DaemonBudgetModeName(DaemonBudgetMode mode) noexcept -> std::string_view
{
    switch (mode)
    {
    case DaemonBudgetMode::Enforce:
        return "enforce";
    case DaemonBudgetMode::Accounting:
        return "accounting";
    case DaemonBudgetMode::Off:
        return "off";
    }
    return "enforce";
}

auto DaemonCacheOwnerName(DaemonCacheOwner owner) noexcept -> std::string_view
{
    switch (owner)
    {
    case DaemonCacheOwner::Sources:
        return "sources";
    case DaemonCacheOwner::StatIndex:
        return "stat_index";
    case DaemonCacheOwner::Summaries:
        return "summaries";
    case DaemonCacheOwner::Programs:
        return "programs";
    case DaemonCacheOwner::Snapshots:
        return "snapshots";
    case DaemonCacheOwner::Targets:
        return "targets";
    case DaemonCacheOwner::Count:
        return "unknown";
    }
    return "unknown";
}

auto ParseDaemonDisabledOwnersMask(std::string_view csv) -> uint8_t
{
    uint8_t mask = 0;
    size_t pos = 0;
    while (pos <= csv.size())
    {
        const size_t k_Comma = csv.find(',', pos);
        const std::string_view k_Raw =
            (k_Comma == std::string_view::npos) ? csv.substr(pos) : csv.substr(pos, k_Comma - pos);
        const std::string k_Token = ToLowerAscii(TrimAscii(k_Raw));
        if (k_Token == "sources")
        {
            mask = static_cast<uint8_t>(mask | OwnerBit(DaemonCacheOwner::Sources));
        }
        else if (k_Token == "stat" || k_Token == "stat_index")
        {
            mask = static_cast<uint8_t>(mask | OwnerBit(DaemonCacheOwner::StatIndex));
        }
        else if (k_Token == "summaries")
        {
            mask = static_cast<uint8_t>(mask | OwnerBit(DaemonCacheOwner::Summaries));
        }
        else if (k_Token == "programs")
        {
            mask = static_cast<uint8_t>(mask | OwnerBit(DaemonCacheOwner::Programs));
        }
        else if (k_Token == "snapshots")
        {
            mask = static_cast<uint8_t>(mask | OwnerBit(DaemonCacheOwner::Snapshots));
        }
        else if (k_Token == "targets")
        {
            mask = static_cast<uint8_t>(mask | OwnerBit(DaemonCacheOwner::Targets));
        }
        else if (k_Token == "all")
        {
            constexpr uint8_t k_AllMask =
                static_cast<uint8_t>((1U << static_cast<uint8_t>(DaemonCacheOwner::Count)) - 1U);
            mask = static_cast<uint8_t>(mask | k_AllMask);
        }

        if (k_Comma == std::string_view::npos)
        {
            break;
        }
        pos = k_Comma + 1;
    }
    return mask;
}

auto QueryEffectiveMemoryLimitBytes(std::string* sourceOut) -> uint64_t
{
#ifdef _WIN32
    uint64_t physBytes = 0;
    MEMORYSTATUSEX memStatus{};
    memStatus.dwLength = sizeof(memStatus);
    if (GlobalMemoryStatusEx(&memStatus) != 0)
    {
        physBytes = static_cast<uint64_t>(memStatus.ullTotalPhys);
    }

    uint64_t jobLimitBytes = 0;
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION jobInfo{};
    if (QueryInformationJobObject(nullptr, JobObjectExtendedLimitInformation, &jobInfo,
                                  static_cast<DWORD>(sizeof(jobInfo)), nullptr) != 0)
    {
        const DWORD k_Flags = jobInfo.BasicLimitInformation.LimitFlags;
        if ((k_Flags & JOB_OBJECT_LIMIT_JOB_MEMORY) != 0 && jobInfo.JobMemoryLimit > 0)
        {
            jobLimitBytes = static_cast<uint64_t>(jobInfo.JobMemoryLimit);
        }
        if ((k_Flags & JOB_OBJECT_LIMIT_PROCESS_MEMORY) != 0 && jobInfo.ProcessMemoryLimit > 0)
        {
            const auto k_ProcLimit = static_cast<uint64_t>(jobInfo.ProcessMemoryLimit);
            jobLimitBytes = (jobLimitBytes == 0) ? k_ProcLimit : std::min(jobLimitBytes, k_ProcLimit);
        }
    }

    if (jobLimitBytes > 0 && (physBytes == 0 || jobLimitBytes <= physBytes))
    {
        if (sourceOut != nullptr)
        {
            *sourceOut = "job_limit";
        }
        return jobLimitBytes;
    }
    if (physBytes > 0)
    {
        if (sourceOut != nullptr)
        {
            *sourceOut = "os_phys";
        }
        return physBytes;
    }
    if (sourceOut != nullptr)
    {
        *sourceOut = "unknown";
    }
    return 0;
#elif defined(__linux__)
    const uint64_t k_PhysBytes = QueryPosixPhysicalMemoryBytes();
    std::optional<uint64_t> cgroupLimit = ReadPositiveUint64File("/sys/fs/cgroup/memory.max");
    if (!cgroupLimit.has_value())
    {
        if (const auto k_V1 = ReadPositiveUint64File("/sys/fs/cgroup/memory/memory.limit_in_bytes");
            k_V1.has_value() && *k_V1 < (uint64_t{1} << 60U))
        {
            cgroupLimit = k_V1;
        }
    }

    if (cgroupLimit.has_value() && (k_PhysBytes == 0 || *cgroupLimit <= k_PhysBytes))
    {
        if (sourceOut != nullptr)
        {
            *sourceOut = "cgroup_limit";
        }
        return *cgroupLimit;
    }
    if (k_PhysBytes > 0)
    {
        if (sourceOut != nullptr)
        {
            *sourceOut = "os_phys";
        }
        return k_PhysBytes;
    }
    if (sourceOut != nullptr)
    {
        *sourceOut = "unknown";
    }
    return 0;
#else
    const uint64_t k_PhysBytes = QueryPosixPhysicalMemoryBytes();
    if (k_PhysBytes > 0)
    {
        if (sourceOut != nullptr)
        {
            *sourceOut = "os_phys";
        }
        return k_PhysBytes;
    }
    if (sourceOut != nullptr)
    {
        *sourceOut = "unknown";
    }
    return 0;
#endif
}

auto ResolveDaemonBudgetConfig(std::optional<std::string_view> profileOverride,
                               std::optional<uint64_t> explicitBytesOverride,
                               std::optional<uint32_t> maxWorkersOverride) -> DaemonBudgetConfig
{
    DaemonBudgetConfig config;
    bool isExplicit = false;

    if (explicitBytesOverride.has_value())
    {
        config.m_Profile = DaemonBudgetProfile::Explicit;
        config.m_Source = "cli_budget";
        config.m_CombinedTargetBytes =
            std::clamp(*explicitBytesOverride, k_DaemonBudgetMinBytes, k_DaemonBudgetMaxBytes);
        isExplicit = true;
    }
    else if (const auto k_EnvBudget = ReadEnvOptional("AGNI_DAEMON_CACHE_BUDGET"); k_EnvBudget.has_value())
    {
        if (const auto k_Parsed = ParseDaemonBudgetSize(*k_EnvBudget); k_Parsed.has_value())
        {
            config.m_Profile = DaemonBudgetProfile::Explicit;
            config.m_Source = "env_budget";
            config.m_CombinedTargetBytes = *k_Parsed;
            isExplicit = true;
        }
    }

    if (config.m_Source == "default")
    {
        if (profileOverride.has_value())
        {
            if (const auto k_Parsed = ParseDaemonBudgetProfile(*profileOverride); k_Parsed.has_value())
            {
                config.m_Profile = *k_Parsed;
                config.m_Source = "cli_profile";
                config.m_CombinedTargetBytes = ProfileBytes(*k_Parsed);
            }
        }
    }

    if (config.m_Source == "default")
    {
        if (const auto k_EnvProfile = ReadEnvOptional("AGNI_DAEMON_PROFILE"); k_EnvProfile.has_value())
        {
            if (const auto k_Parsed = ParseDaemonBudgetProfile(*k_EnvProfile); k_Parsed.has_value())
            {
                config.m_Profile = *k_Parsed;
                config.m_Source = "env_profile";
                config.m_CombinedTargetBytes = ProfileBytes(*k_Parsed);
            }
        }
    }

    if (config.m_Source == "default")
    {
        config.m_Profile = DaemonBudgetProfile::Balanced;
        config.m_CombinedTargetBytes = ProfileBytes(DaemonBudgetProfile::Balanced);
    }

    config.m_ProfileName = std::string(DaemonBudgetProfileName(config.m_Profile));

    if (const auto k_EnvMode = ReadEnvOptional("AGNI_DAEMON_BUDGET_MODE"); k_EnvMode.has_value())
    {
        if (const auto k_Parsed = ParseDaemonBudgetMode(*k_EnvMode); k_Parsed.has_value())
        {
            config.m_Mode = *k_Parsed;
        }
    }

    if (const auto k_EnvDisable = ReadEnvOptional("AGNI_DAEMON_CACHE_DISABLE"); k_EnvDisable.has_value())
    {
        config.m_DisabledOwnersMask = ParseDaemonDisabledOwnersMask(*k_EnvDisable);
    }

    config.m_MaxWorkers = maxWorkersOverride.has_value()
                              ? std::clamp(*maxWorkersOverride, uint32_t{1}, k_DaemonMaxPoolWorkers)
                              : ResolveDaemonMaxWorkers();

    std::string limitSource;
    config.m_OsMemoryLimitBytes = QueryEffectiveMemoryLimitBytes(&limitSource);
    if (config.m_OsMemoryLimitBytes > 0)
    {
        const uint64_t k_ClampLimit =
            isExplicit ? MulFractionFloor(config.m_OsMemoryLimitBytes, 3ULL, 4ULL) : config.m_OsMemoryLimitBytes / 2ULL;
        const bool k_CanApplyClamp = !isExplicit || config.m_OsMemoryLimitBytes >= k_DaemonBudgetMinBytes * 2ULL;
        if (k_CanApplyClamp && k_ClampLimit > 0 && config.m_CombinedTargetBytes > k_ClampLimit)
        {
            config.m_CombinedTargetBytes = std::max(k_DaemonBudgetMinBytes, k_ClampLimit);
            config.m_Source += "+clamped_";
            config.m_Source += limitSource.empty() ? std::string("unknown") : limitSource;
        }
    }

    const uint32_t k_WorkerDivisor = std::max<uint32_t>(1U, config.m_MaxWorkers);
    config.m_WorkerTargetBytes =
        std::max(k_DaemonBudgetMinBytes, config.m_CombinedTargetBytes / static_cast<uint64_t>(k_WorkerDivisor));
    config.m_HighWatermarkBytes = MulFractionFloor(config.m_WorkerTargetBytes, 90ULL, 100ULL);
    config.m_LowWatermarkBytes = MulFractionFloor(config.m_WorkerTargetBytes, 75ULL, 100ULL);
    return config;
}

auto FormatDaemonBudgetSummaryJson(const DaemonBudgetSnapshot& snap) -> std::string
{
    std::string out;
    out.reserve(1024);
    out.push_back('{');
    bool first = true;
    AppendJsonStringField(out, "profile", snap.m_Config.m_ProfileName, first);
    AppendJsonStringField(out, "source", snap.m_Config.m_Source, first);
    AppendJsonStringField(out, "mode", DaemonBudgetModeName(snap.m_Config.m_Mode), first);
    AppendJsonUintField(out, "max_workers", static_cast<uint64_t>(snap.m_Config.m_MaxWorkers), first);
    AppendJsonUintField(out, "combined_target_bytes", snap.m_Config.m_CombinedTargetBytes, first);
    AppendJsonUintField(out, "worker_target_bytes", snap.m_Config.m_WorkerTargetBytes, first);
    AppendJsonUintField(out, "high_watermark_bytes", snap.m_Config.m_HighWatermarkBytes, first);
    AppendJsonUintField(out, "low_watermark_bytes", snap.m_Config.m_LowWatermarkBytes, first);
    AppendJsonUintField(out, "os_memory_limit_bytes", snap.m_Config.m_OsMemoryLimitBytes, first);
    AppendJsonUintField(out, "retained_bytes", snap.m_RetainedBytes, first);
    AppendJsonUintField(out, "pinned_bytes", snap.m_PinnedBytes, first);
    AppendJsonUintField(out, "pinned_count", snap.m_PinnedCount, first);
    AppendJsonUintField(out, "transient_bytes", snap.m_TransientBytes, first);
    AppendJsonUintField(out, "peak_transient_bytes", snap.m_PeakTransientBytes, first);
    AppendJsonUintField(out, "observed_rss_bytes", snap.m_ObservedRssBytes, first);
    AppendJsonUintField(out, "trims", snap.m_Trims, first);
    AppendJsonUintField(out, "stale_publish_suppressed", snap.m_StalePublishSuppressed, first);
    AppendJsonUintField(out, "cancellations", snap.m_Cancellations, first);
    AppendJsonUintField(out, "admissions", snap.m_TotalAdmissions, first);
    AppendJsonUintField(out, "promotions", snap.m_TotalPromotions, first);
    AppendJsonUintField(out, "reuses", snap.m_TotalReuses, first);
    AppendJsonUintField(out, "evictions", snap.m_TotalEvictions, first);
    AppendJsonUintField(out, "admit_blocked", snap.m_TotalAdmitBlocked, first);
    AppendJsonUintField(out, "bytes_evicted", snap.m_TotalBytesEvicted, first);
    AppendJsonUintField(out, "bytes_saved", snap.m_TotalBytesSaved, first);

    AppendJsonFieldKey(out, "owners", first);
    out.push_back('{');
    bool firstOwner = true;
    constexpr auto k_OwnerCount = static_cast<size_t>(DaemonCacheOwner::Count);
    for (size_t idx = 0; idx < k_OwnerCount; ++idx)
    {
        const auto k_Owner = static_cast<DaemonCacheOwner>(idx);
        const DaemonOwnerUsage& usage = snap.m_Owners[idx];
        AppendJsonFieldKey(out, DaemonCacheOwnerName(k_Owner), firstOwner);
        out.push_back('{');
        bool firstField = true;
        AppendJsonUintField(out, "entries", usage.m_Entries, firstField);
        AppendJsonUintField(out, "retained_bytes", usage.m_RetainedBytes, firstField);
        AppendJsonUintField(out, "admissions", usage.m_Admissions, firstField);
        AppendJsonUintField(out, "promotions", usage.m_Promotions, firstField);
        AppendJsonUintField(out, "reuses", usage.m_Reuses, firstField);
        AppendJsonUintField(out, "evictions", usage.m_Evictions, firstField);
        AppendJsonUintField(out, "admit_blocked", usage.m_AdmitBlocked, firstField);
        AppendJsonUintField(out, "bytes_evicted", usage.m_BytesEvicted, firstField);
        AppendJsonUintField(out, "bytes_saved", usage.m_BytesSaved, firstField);
        out.push_back('}');
    }
    out.push_back('}');
    out.push_back('}');
    return out;
}

} // namespace Agni
