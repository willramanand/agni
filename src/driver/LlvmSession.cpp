#include "driver/LlvmSession.hpp"

#include <cstdint>
#include <mutex>
#include <utility>

#include "backend/llvm/Emit.hpp"
#include "Daemon.hpp"
#include "daemon/DaemonCache.hpp"

namespace Agni
{

auto DriverLlvmPool() -> LlvmPoolPolicy
{
    static std::once_flag once;
    std::call_once(once,
                   []
                   {
                       DaemonRegisterExtraEvictHook(&EvictTargetMachinePool);
                       DaemonRegisterExtraStatsHook(DaemonCacheOwner::Targets,
                                                    []() -> std::pair<uint64_t, uint64_t>
                                                    {
                                                        const auto k_S = GetTargetMachinePoolStats();
                                                        return {k_S.m_Entries, k_S.m_EstimatedBytes};
                                                    });
                   });
    const bool k_Resident = DaemonIsServerProcess();
    const bool k_AllowRetention = !k_Resident || DaemonIsOwnerRetentionEnabled(DaemonCacheOwner::Targets);
    return {k_Resident, &DaemonNoteCacheHit, k_AllowRetention};
}

} // namespace Agni
