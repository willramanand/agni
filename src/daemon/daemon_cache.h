#ifndef AGNI_SRC_DAEMON_DAEMON_CACHE_H_
#define AGNI_SRC_DAEMON_DAEMON_CACHE_H_

// Phase 4A: Warm in-memory compiler caches for the resident daemon (`agni
// --daemon-serve`).
//
// All caches are disabled outside daemon mode (`daemon_is_server_process() ==
// false`) so cold single-shot builds behave identically to before, and all
// caches are cleared on RSS pressure or daemon shutdown via
// `daemon_cache_evict_all()`.
//
#include <cstdint>

namespace crux {

// --- Cache management & stats ---

// Marks that the current daemon request hit at least one warm in-memory cache.
void daemon_note_cache_hit() noexcept;
bool daemon_consume_cache_hit() noexcept;

// Returns total cached entries across all in-memory daemon caches.
uint64_t daemon_cache_total_entries();

// Evicts all in-memory daemon caches (parsed modules, stat-index, summaries,
// warm programs, and LLVMTargetMachine pool via registered callback).
using DaemonExtraEvictHook = void (*)();
void daemon_register_extra_evict_hook(DaemonExtraEvictHook hook);
void daemon_cache_evict_all();

}  // namespace crux

#endif  // AGNI_SRC_DAEMON_DAEMON_CACHE_H_
