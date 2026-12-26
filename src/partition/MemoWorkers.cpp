#include "partition/MemoWorkers.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "base/concurrency/WorkerLimits.hpp"
#include "base/concurrency/WorkerPool.hpp"
#include "model/Arena.hpp"
#include "model/Program.hpp"
#include "partition/InstanceCounters.hpp"
#include "partition/Instantiator.hpp"
#include "partition/Partition.hpp"
#include "partition/SpecializationDedup.hpp"

namespace Agni
{

namespace
{
auto CloneBody(const MemoBodyJob& job, Partition& result, Instantiator& instantiator) -> bool
{
    auto f = instantiator.CreateMemoShell(*job.m_Tmpl, job.m_Args, job.m_Unit, job.m_LinkName);
    if (instantiator.Bailed())
    {
        return false;
    }
    instantiator.CloneMemoBody(*f, *job.m_Tmpl, job.m_Args, job.m_Unit, job.m_NextSym);
    if (instantiator.Bailed())
    {
        return false;
    }
    result.m_Instances[job.m_Idx] = std::move(f);
    return true;
}
} // namespace

auto MemoBodyJobs::RunParallel(Program& program, Partition& result, Instantiator& instantiator, bool trace) -> size_t
{
    if (m_Parallel.empty())
    {
        return 0;
    }
    const size_t k_MaxW = std::max<size_t>(1, PhysicalCpus());
    const size_t k_BySize = std::max<size_t>(1, m_Parallel.size() / 64);
    const size_t k_Workers = m_Parallel.size() < 64 ? 1 : std::min(k_MaxW, k_BySize);

    if (k_Workers == 1)
    {
        for (const auto& job : m_Parallel)
        {
            if (!CloneBody(job, result, instantiator))
            {
                break;
            }
        }
        return k_Workers;
    }

    // Each worker keeps an arena and clone state before merging either into the
    // caller's partition.
    std::vector<std::shared_ptr<AstArena>> workerArenas(k_Workers);
    std::vector<std::unique_ptr<Instantiator>> workerInsts(k_Workers);
    std::vector<uint8_t> needsSerial(m_Parallel.size(), 0);
    std::vector<const char*> bailWhy(m_Parallel.size(), nullptr);
    const size_t k_TotalJobs = m_Parallel.size();
    SpecializationDedup dedup;
    RunPool(k_Workers, k_Workers,
            [&](size_t w)
            {
                const size_t k_Lo = (k_TotalJobs * w) / k_Workers;
                const size_t k_Hi = (k_TotalJobs * (w + 1)) / k_Workers;
                auto arena = std::make_shared<AstArena>();
                const AstArenaScope k_Scope(arena.get());
                auto wInst = std::make_unique<Instantiator>(program, result, InstanceCounters{},
                                                            Instantiator::Mode::ParallelReplay);
                wInst->SetHasGenericFrames(instantiator.GetHasGenericFrames());
                for (size_t j = k_Lo; j < k_Hi; ++j)
                {
                    const auto& job = m_Parallel[j];
                    const auto k_Claim = dedup.Claim(job.m_LinkName);
                    if (k_Claim.m_Status == SpecClaimStatus::ReusedReady)
                    {
                        if (job.m_Idx != k_Claim.m_Index)
                        {
                            needsSerial[j] = 1;
                            bailWhy[j] = "dup_slot";
                        }
                        continue;
                    }
                    if (k_Claim.m_Status != SpecClaimStatus::ComputeOwner)
                    {
                        needsSerial[j] = 1;
                        bailWhy[j] = k_Claim.m_Status == SpecClaimStatus::CycleDetected ? "dedup_cycle"
                                                                                        : "dedup_failed";
                        continue;
                    }
                    if (!CloneBody(job, result, *wInst))
                    {
                        dedup.FinishFailure(job.m_LinkName);
                        needsSerial[j] = 1;
                        bailWhy[j] = wInst->BailReason();
                        wInst->ResetBail();
                    }
                    else
                    {
                        dedup.FinishSuccess(job.m_LinkName, job.m_Idx);
                    }
                }
                workerArenas[w] = std::move(arena);
                workerInsts[w] = std::move(wInst);
                return true;
            });
    for (size_t w = 0; w < k_Workers; ++w)
    {
        if (workerArenas[w])
        {
            result.m_RetainedArenas.push_back(std::move(workerArenas[w]));
        }
        if (workerInsts[w])
        {
            instantiator.MergeStorage(*workerInsts[w]);
            instantiator.MergeSpecStats(*workerInsts[w]);
        }
    }
    for (size_t j = 0; j < k_TotalJobs; ++j)
    {
        if (needsSerial[j])
        {
            m_Serial.push_back(std::move(m_Parallel[j]));
        }
    }
    if (trace)
    {
        std::unordered_map<std::string_view, size_t> whyCounts;
        for (size_t j = 0; j < k_TotalJobs; ++j)
        {
            if (needsSerial[j] && bailWhy[j])
            {
                ++whyCounts[bailWhy[j]];
            }
        }
        for (const auto& [k_Rw, k_Rc] : whyCounts)
        {
            std::cerr << "  bail " << k_Rw << "=" << k_Rc << "\n";
        }
    }

    return k_Workers;
}

void MemoBodyJobs::RunSerial(Partition& result, Instantiator& instantiator) const
{
    for (const auto& job : m_Serial)
    {
        if (!CloneBody(job, result, instantiator))
        {
            break;
        }
    }
}

} // namespace Agni
