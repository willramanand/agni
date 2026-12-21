#pragma once

// Phase 4A: Warm in-memory compiler caches for the resident daemon (`agni
// --daemon-serve`).
//
// All caches are disabled outside daemon mode (`daemon_is_server_process() ==
// false`) so cold single-shot builds behave identically to before, and all
// caches are cleared on RSS pressure or daemon shutdown via
// `DaemonCacheEvictAll()`.
//
#include <cstdint>

namespace Agni
{

// --- Cache management & stats ---

// Marks that the current daemon request hit at least one warm in-memory cache.
void DaemonNoteCacheHit() noexcept;
auto DaemonConsumeCacheHit() noexcept -> bool;

// Returns total cached entries across all in-memory daemon caches.
auto DaemonCacheTotalEntries() -> uint64_t;

// Evicts all in-memory daemon caches (parsed modules, stat-index, summaries,
// warm programs, and LLVMTargetMachine pool via registered callback).
using DaemonExtraEvictHook = void (*)();
void DaemonRegisterExtraEvictHook(DaemonExtraEvictHook hook);
void DaemonCacheEvictAll();

} // namespace Agni
