#include "driver/LlvmSession.hpp"

#include <mutex>

#include "backend/llvm/Emit.hpp"
#include "daemon.hpp"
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
                   });
    return {daemon_is_server_process(), &DaemonNoteCacheHit};
}

} // namespace Agni
