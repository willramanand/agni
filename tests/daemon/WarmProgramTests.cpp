#include "daemon/WarmProgram.hpp"

#include <iostream>
#include <memory>
#include <string>
#include <utility>

#include "daemon.hpp"
#include "daemon/DaemonCache.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "model/Program.hpp"

namespace
{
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
    Agni::daemon_set_server_process(true);
    DaemonStoreWarmProgram(Entry("first", "a"));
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
    Agni::daemon_set_server_process(false);
    if (!k_Ok)
    {
        std::cerr << "warm program ownership, warning order or request hit "
                     "accounting changed\n";
    }
    return k_Ok ? 0 : 1;
}
