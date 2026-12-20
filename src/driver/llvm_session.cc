#include "driver/llvm_session.h"

#include <mutex>

#include "backend/llvm/emit.h"
#include "daemon.hpp"
#include "daemon/daemon_cache.h"

namespace crux {

LlvmPoolPolicy DriverLlvmPool() {
  static std::once_flag once;
  std::call_once(
      once, [] { daemon_register_extra_evict_hook(&EvictTargetMachinePool); });
  return {daemon_is_server_process(), &daemon_note_cache_hit};
}

}  // namespace crux
