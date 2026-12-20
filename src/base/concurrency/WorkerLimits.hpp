#pragma once

#include <cstddef>

namespace Agni
{

// Logical CPUs this process may run on: its CPU affinity (taskset, cpusets,
// start /affinity) where the OS reports one, else
// std::thread::hardware_concurrency(); at least 1.
auto AvailableCpus() -> std::size_t;
// Physical CPU cores on this host (fallback to AvailableCpus() if unknown); at
// least 1.
auto PhysicalCpus() -> std::size_t;
// Headroom-aware default worker count for general pools (hashing, verification,
// frontend), respecting AGNI_JOBS and OS CPU affinity; at least 1, at most
// `count` (or 1 if 0).
auto DefaultWorkers(std::size_t count) -> std::size_t;
// Headroom-aware default worker count for codegen and linking at `opt_level`
// (`explicit_jobs` > 0 overrides the default); caps O0 at 10 and O1..O3 at
// min(PhysicalCpus(), HeadroomBudget()) to use physical cores without
// oversubscribing SMT threads or starving foreground apps.
auto DefaultCodegenWorkers(std::size_t count, int optLevel, std::size_t explicitJobs = 0) -> std::size_t;
// P2 b3: worker count for the parallel frontend (the loader's prefetch waves)
// for count items. Agni `-j N` sets the cap (SetFrontendJobs; 0 =
// headroom-aware DefaultWorkers); AGNI_FRONTEND_THREADS=N overrides it, so 1
// runs the serial frontend.
void SetFrontendJobs(std::size_t jobs);
auto FrontendWorkers(std::size_t count) -> std::size_t;

// Read the kill switch once per body-check request. Planning, batch sizing
// and dispatch must agree about whether this request can use workers.
struct BodyWorkerPolicy
{
    bool m_Enabled;
    std::size_t m_ExplicitJobs;
    [[nodiscard]]
    auto Workers(std::size_t tasks) const -> std::size_t;
};

auto ReadBodyWorkerPolicy(std::size_t explicitJobs = 0) -> BodyWorkerPolicy;

// True only for an explicit -j request. The global jobserver respects a
// separately configured system-wide limit even in this mode.
auto HasExplicitJobs() noexcept -> bool;

} // namespace Agni
