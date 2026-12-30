#include "base/concurrency/AdmissionBudget.hpp"
#include "base/concurrency/SchedulerTrace.hpp"
#include "base/concurrency/WorkerPool.hpp"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace
{

constexpr std::uint64_t k_MiB = std::uint64_t{1024} * std::uint64_t{1024};

void Require(bool pass, const char* message) noexcept
{
    if (!pass)
    {
        std::cerr << "FAIL " << message << '\n';
        std::exit(1);
    }
}

auto FindStage(const std::vector<Agni::StageScheduleRecord>& stages, const char* name) noexcept
    -> const Agni::StageScheduleRecord*
{
    for (const auto& record : stages)
    {
        if (record.m_Stage == name)
        {
            return &record;
        }
    }
    return nullptr;
}

void TestPermitAndMemoryConservation()
{
    constexpr std::size_t k_CpuCap = 8;
    constexpr std::uint64_t k_MemCap = std::uint64_t{256} * k_MiB;
    constexpr std::size_t k_ThreadCount = 12;
    constexpr std::size_t k_Iterations = 250;

    Require(std::strlen(Agni::ResourceClassName(Agni::ResourceClass::General)) > 0, "General class name empty");
    Require(Agni::EstimatedTransientBytes(Agni::ResourceClass::LlvmCodegen) == std::uint64_t{48} * k_MiB,
            "LlvmCodegen transient estimate must be 48 MiB");
    Require(Agni::EstimatedTransientBytes(Agni::ResourceClass::FrontendBody) > 0,
            "FrontendBody transient estimate must be non-zero");

    Agni::AdmissionBudget budget(k_CpuCap, k_MemCap, 0);
    Require(budget.LinkerThreadBudget(0) == 0, "LinkerThreadBudget(0) must stay 0");
    Require(budget.LinkerThreadBudget(1) == 1, "LinkerThreadBudget(1) must stay 1");
    Require(budget.LinkerThreadBudget(32) == k_CpuCap, "LinkerThreadBudget must clamp to CPU capacity");

    std::atomic<bool> start{false};
    std::vector<std::thread> threads;
    threads.reserve(k_ThreadCount);

    constexpr std::array<Agni::ResourceClass, 5> k_Classes = {
        Agni::ResourceClass::General,     Agni::ResourceClass::FrontendBody, Agni::ResourceClass::BorrowCheck,
        Agni::ResourceClass::FastCodegen, Agni::ResourceClass::LlvmCodegen,
    };

    for (std::size_t t = 0; t < k_ThreadCount; ++t)
    {
        threads.emplace_back(
            [&, t]()
            {
                while (!start.load(std::memory_order_acquire))
                {
                    std::this_thread::yield();
                }
                for (std::size_t i = 0; i < k_Iterations; ++i)
                {
                    const Agni::ResourceClass k_Cls = k_Classes[(t + i) % k_Classes.size()];
                    const std::size_t k_Want = ((t + i) % 4) + 1;
                    Agni::AdmissionLease lease = budget.Acquire(k_Cls, k_Want, k_Want * 2);
                    const Agni::AdmissionStats k_Mid = budget.Snapshot();
                    Require(k_Mid.m_ActiveCpuPermits <= k_CpuCap, "active CPU permits exceeded capacity");
                    Require(k_Mid.m_ActiveTransientBytes <= k_MemCap, "active transient bytes exceeded capacity");
                    if (lease.Workers() > 0 && (i % 7 == 0))
                    {
                        std::this_thread::yield();
                    }
                    if (i % 3 == 0)
                    {
                        lease.Release();
                    }
                }
            });
    }

    start.store(true, std::memory_order_release);
    for (auto& th : threads)
    {
        th.join();
    }

    const Agni::AdmissionStats k_Stats = budget.Snapshot();
    Require(k_Stats.m_ActiveCpuPermits == 0, "active CPU permits leaked after concurrent acquire/release");
    Require(k_Stats.m_ActiveTransientBytes == 0, "active transient bytes leaked after concurrent acquire/release");
    Require(k_Stats.m_PeakCpuPermits <= k_CpuCap, "peak CPU permits exceeded capacity");
    Require(k_Stats.m_PeakTransientBytes <= k_MemCap, "peak transient bytes exceeded capacity");
    Require(k_Stats.m_TotalLeases > 0, "expected non-zero total leases");
}

void TestMemoryClamping()
{
    Agni::AdmissionBudget budget(8, std::uint64_t{64} * k_MiB, 0);
    {
        const Agni::AdmissionLease k_Lease = budget.Acquire(Agni::ResourceClass::LlvmCodegen, 8, 8);
        Require(k_Lease.Workers() == 1, "64 MiB budget with 48 MiB LlvmCodegen must clamp workers to 1");
        Require(k_Lease.MemoryClamped(), "64 MiB budget acquisition must report MemoryClamped()");
        Require(!k_Lease.ForwardProgressFallback(), "fitting 1 worker must not set ForwardProgressFallback()");

        const Agni::AdmissionStats k_During = budget.Snapshot();
        Require(k_During.m_MemoryClampedLeases >= 1, "m_MemoryClampedLeases must increment on memory clamp");
        Require(k_During.m_ActiveCpuPermits == 1, "expected 1 active CPU permit while lease held");
        Require(k_During.m_ActiveTransientBytes == std::uint64_t{48} * k_MiB,
                "expected 48 MiB active transient bytes while lease held");
    }

    const Agni::AdmissionStats k_After = budget.Snapshot();
    Require(k_After.m_ActiveCpuPermits == 0, "active CPU permits must return to 0 after release");
    Require(k_After.m_ActiveTransientBytes == 0, "active transient bytes must return to 0 after release");
}

void TestForwardProgressAntiDeadlock()
{
    Agni::AdmissionBudget budget(4, std::uint64_t{16} * k_MiB, 0);
    {
        const Agni::AdmissionLease k_Lease = budget.Acquire(Agni::ResourceClass::LlvmCodegen, 4, 4);
        Require(k_Lease.Workers() == 1, "idle budget smaller than one task must grant 1 worker for forward progress");
        Require(k_Lease.ForwardProgressFallback(), "forward-progress grant must report ForwardProgressFallback()");

        const Agni::AdmissionStats k_During = budget.Snapshot();
        Require(k_During.m_ForwardProgressFallbacks >= 1, "m_ForwardProgressFallbacks must increment");
        Require(k_During.m_ActiveCpuPermits == 1, "expected 1 active permit during fallback lease");
        Require(k_During.m_ActiveTransientBytes <= std::uint64_t{16} * k_MiB,
                "fallback reserved bytes must not exceed budget capacity");
    }

    const Agni::AdmissionStats k_After = budget.Snapshot();
    Require(k_After.m_ActiveCpuPermits == 0, "active CPU permits must return to 0 after fallback release");
    Require(k_After.m_ActiveTransientBytes == 0, "active transient bytes must return to 0 after fallback release");
}

void TestNestedRunPoolExNonDeadlock()
{
    constexpr std::size_t k_Outer = 16;
    constexpr std::size_t k_Inner = 8;
    std::array<std::atomic<std::uint32_t>, k_Outer * k_Inner> hits{};
    Agni::AdmissionBudget budget(4, std::uint64_t{256} * k_MiB, 0);

    const Agni::PoolRunOptions k_OuterOpts{
        "ut_nested_outer", Agni::ResourceClass::FrontendBody, false, true, 1, 1, false, &budget,
    };
    const Agni::PoolRunOptions k_InnerOpts{
        "ut_nested_inner", Agni::ResourceClass::General, false, true, 1, 1, false, &budget,
    };

    Agni::RunPoolEx(4, k_Outer, k_OuterOpts,
                    [&](std::size_t outerIdx) -> bool
                    {
                        Agni::RunPoolEx(4, k_Inner, k_InnerOpts,
                                        [&](std::size_t innerIdx) -> bool
                                        {
                                            hits[(outerIdx * k_Inner) + innerIdx].fetch_add(1,
                                                                                            std::memory_order_relaxed);
                                            return true;
                                        });
                        return true;
                    });

    for (std::size_t i = 0; i < k_Outer * k_Inner; ++i)
    {
        Require(hits[i].load(std::memory_order_relaxed) == 1, "nested RunPoolEx item did not run exactly once");
    }

    const Agni::AdmissionStats k_After = budget.Snapshot();
    Require(k_After.m_ActiveCpuPermits == 0, "active CPU permits leaked after nested RunPoolEx");
    Require(k_After.m_ActiveTransientBytes == 0, "active transient bytes leaked after nested RunPoolEx");
}

void TestFailureDrainWithMicroBatch()
{
    constexpr std::size_t k_Count = 100;
    constexpr std::size_t k_FailIndex = 23;
    std::array<std::atomic<std::uint32_t>, k_Count> hits{};
    std::atomic<std::uint32_t> localFailures{0};
    Agni::AdmissionBudget budget(4, std::uint64_t{256} * k_MiB, 0);

    Agni::SetSchedulerTraceOverrideForTest(true);
    Agni::ResetSchedulerTraceForRequest();

    const Agni::PoolRunOptions k_Opts{
        "ut_fail_drain", Agni::ResourceClass::FrontendBody, false, true, 1, 8, true, &budget,
    };

    Agni::RunPoolEx(4, k_Count, k_Opts,
                    [&](std::size_t idx) -> bool
                    {
                        hits[idx].fetch_add(1, std::memory_order_relaxed);
                        if (idx == k_FailIndex)
                        {
                            localFailures.fetch_add(1, std::memory_order_relaxed);
                            return false;
                        }
                        return true;
                    });

    const auto k_Stages = Agni::SnapshotStageSchedules();
    Agni::SetSchedulerTraceOverrideForTest(std::nullopt);

    for (std::size_t i = 0; i < k_FailIndex; ++i)
    {
        Require(hits[i].load(std::memory_order_relaxed) == 1, "index below failure did not run exactly once");
    }
    Require(localFailures.load(std::memory_order_relaxed) == 1, "expected task index 23 failure to execute once");

    const Agni::StageScheduleRecord* const k_Stage = FindStage(k_Stages, "ut_fail_drain");
    Require(k_Stage != nullptr, "SchedulerTrace missing ut_fail_drain stage");
    Require(k_Stage->m_Failures >= 1, "SchedulerTrace did not capture failure count");

    const Agni::AdmissionStats k_After = budget.Snapshot();
    Require(k_After.m_ActiveCpuPermits == 0, "active CPU permits leaked after failure drain");
    Require(k_After.m_ActiveTransientBytes == 0, "active transient bytes leaked after failure drain");
}

void TestMicroBatchCompletenessAndTrace()
{
    constexpr std::size_t k_Count = 256;
    std::array<std::atomic<std::uint32_t>, k_Count> hits{};
    Agni::AdmissionBudget budget(4, std::uint64_t{256} * k_MiB, 0);

    Agni::SetSchedulerTraceOverrideForTest(true);
    Agni::ResetSchedulerTraceForRequest();

    const Agni::PoolRunOptions k_Opts{
        "ut_batch", Agni::ResourceClass::FrontendBody, false, true, 1, 16, true, &budget,
    };

    Agni::RunPoolEx(4, k_Count, k_Opts,
                    [&](std::size_t idx) -> bool
                    {
                        hits[idx].fetch_add(1, std::memory_order_relaxed);
                        return true;
                    });

    const auto k_Stages = Agni::SnapshotStageSchedules();
    Agni::SetSchedulerTraceOverrideForTest(std::nullopt);

    for (std::size_t i = 0; i < k_Count; ++i)
    {
        Require(hits[i].load(std::memory_order_relaxed) == 1, "micro-batched index did not run exactly once");
    }

    const Agni::StageScheduleRecord* const k_Stage = FindStage(k_Stages, "ut_batch");
    Require(k_Stage != nullptr, "SchedulerTrace missing ut_batch stage");
    Require(k_Stage->m_MicroBatched, "ut_batch must record m_MicroBatched == true");
    Require(k_Stage->m_BatchesDispatched > 0 && k_Stage->m_BatchesDispatched < k_Count,
            "ut_batch must dispatch fewer batches than total tasks");

    const Agni::AdmissionStats k_After = budget.Snapshot();
    Require(k_After.m_ActiveCpuPermits == 0, "active CPU permits leaked after ut_batch");
    Require(k_After.m_ActiveTransientBytes == 0, "active transient bytes leaked after ut_batch");
}

} // namespace

auto main() -> int
{
    TestPermitAndMemoryConservation();
    TestMemoryClamping();
    TestForwardProgressAntiDeadlock();
    TestNestedRunPoolExNonDeadlock();
    TestFailureDrainWithMicroBatch();
    TestMicroBatchCompletenessAndTrace();
    return 0;
}
