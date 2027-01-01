#include "daemon/WarmProgram.hpp"

#include <cstdint>
#include <iostream>
#include <memory>
#include <optional>
#include <string>
#include <utility>

#include "Daemon.hpp"
#include "daemon/DaemonBudget.hpp"
#include "daemon/DaemonCache.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "model/Program.hpp"
#include "platform/Environment.hpp"

namespace
{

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

auto MakeDeterministicBudget() -> Agni::DaemonBudgetConfig
{
    constexpr uint64_t k_TargetBytes = uint64_t{16} << 20U;
    Agni::DaemonBudgetConfig cfg;
    cfg.m_Profile = Agni::DaemonBudgetProfile::Explicit;
    cfg.m_Mode = Agni::DaemonBudgetMode::Enforce;
    cfg.m_ProfileName = "explicit";
    cfg.m_Source = "test";
    cfg.m_MaxWorkers = 1U;
    cfg.m_CombinedTargetBytes = k_TargetBytes;
    cfg.m_WorkerTargetBytes = k_TargetBytes;
    cfg.m_HighWatermarkBytes = (k_TargetBytes / 100ULL) * 90ULL;
    cfg.m_LowWatermarkBytes = (k_TargetBytes / 100ULL) * 75ULL;
    cfg.m_DisabledOwnersMask = 0U;
    return cfg;
}

auto Entry(std::string key, const std::string& warning = {}) -> std::unique_ptr<Agni::WarmProgramEntry>
{
    auto entry = std::make_unique<Agni::WarmProgramEntry>();
    entry->m_ContextKey = std::move(key);
    entry->m_Program = std::make_unique<Agni::Program>();
    entry->m_UnitWarnings.resize(2);
    if (!warning.empty())
    {
        Agni::Diagnostic first{};
        first.m_Message = warning + " first";
        first.m_Sequence = 8;
        entry->m_UnitWarnings[1].push_back(first);
        first.m_Message = warning + " second";
        first.m_Sequence = 11;
        entry->m_UnitWarnings[1].push_back(first);
        entry->m_ExtraNonRootWarnings.push_back(first);
    }
    return entry;
}

auto MatchesWarnings(const Agni::WarmProgramEntry& entry, const std::string& name) -> bool
{
    if (entry.m_UnitWarnings.size() != 2 || !entry.m_UnitWarnings[0].empty())
    {
        return false;
    }
    const auto& warnings = entry.m_UnitWarnings[1];
    return warnings.size() == 2 && warnings[0].m_Message == name + " first" && warnings[0].m_Sequence == 8 &&
           warnings[1].m_Message == name + " second" && warnings[1].m_Sequence == 11 &&
           entry.m_ExtraNonRootWarnings.size() == 1 &&
           entry.m_ExtraNonRootWarnings[0].m_Message == warnings[1].m_Message;
}

auto CheckRequests() -> bool
{
    using Agni::DaemonCacheTotalEntries;
    using Agni::DaemonConsumeCacheHit;
    using Agni::DaemonStoreWarmProgram;
    using Agni::DaemonTakeWarmProgram;
    DaemonStoreWarmProgram(Entry("disabled"));
    if (DaemonCacheTotalEntries() != 0 || DaemonConsumeCacheHit())
    {
        return false;
    }
    const EnvOverrideGuard k_ClearProfile("AGNI_DAEMON_PROFILE");
    const EnvOverrideGuard k_ClearBudget("AGNI_DAEMON_CACHE_BUDGET");
    const EnvOverrideGuard k_ClearMode("AGNI_DAEMON_BUDGET_MODE");
    const EnvOverrideGuard k_ClearDisable("AGNI_DAEMON_CACHE_DISABLE");
    Agni::DaemonSetServerProcess(true);
    Agni::DaemonConfigureBudget(MakeDeterministicBudget());
    if (!Agni::DaemonIsOwnerRetentionEnabled(Agni::DaemonCacheOwner::Programs))
    {
        return false;
    }
    DaemonStoreWarmProgram(Entry("first", "a"));
    if (DaemonCacheTotalEntries() != 1)
    {
        return false;
    }
    DaemonStoreWarmProgram(Entry("second", "b"));
    auto program = DaemonTakeWarmProgram("first");
    if (!program || !MatchesWarnings(*program, "a") || DaemonTakeWarmProgram("first") || DaemonCacheTotalEntries() != 1)
    {
        return false;
    }
    Agni::DaemonNoteCacheHit();
    Agni::DaemonNoteCacheHit();
    if (!DaemonConsumeCacheHit() || DaemonConsumeCacheHit())
    {
        return false;
    }
    DaemonStoreWarmProgram(std::move(program));
    DaemonStoreWarmProgram(Entry("first"));
    if (DaemonCacheTotalEntries() != 2)
    {
        return false;
    }
    program = DaemonTakeWarmProgram("first");
    if (!program || program->m_UnitWarnings.size() != 2 || !program->m_UnitWarnings[0].empty() ||
        !program->m_UnitWarnings[1].empty() || !program->m_ExtraNonRootWarnings.empty() || DaemonConsumeCacheHit())
    {
        return false;
    }
    auto other = DaemonTakeWarmProgram("second");
    if (!other || !MatchesWarnings(*other, "b") || DaemonCacheTotalEntries() != 0)
    {
        return false;
    }
    DaemonStoreWarmProgram(std::move(other));
    Agni::DaemonCacheEvictAll();
    return DaemonCacheTotalEntries() == 0 && !DaemonTakeWarmProgram("second");
}
} // namespace

auto main() -> int
{
    const bool k_Ok = CheckRequests();
    Agni::DaemonCacheEvictAll();
    Agni::DaemonSetServerProcess(false);
    if (!k_Ok)
    {
        std::cerr << "warm program ownership, warning order or request hit "
                     "accounting changed\n";
    }
    return k_Ok ? 0 : 1;
}
