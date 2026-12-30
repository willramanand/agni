#include "driver/WarmStore.hpp"

#include <cstddef>
#include <memory>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "daemon/DaemonCache.hpp"
#include "daemon/WarmProgram.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "driver/Dependencies.hpp"
#include "driver/WarmRecheck.hpp"
#include "model/BodySummaries.hpp"
#include "model/Function.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"
#include "source/SourceFile.hpp"
#include "source/SourceLimits.hpp"

namespace Agni
{
namespace
{
// Async frames can point into a transient partition after code generation.
auto HasAsyncFrames(const Program& program) -> bool
{
    if (program.m_PartitionMutatedAsync)
    {
        return true;
    }
    for (const auto& u : program.m_Units)
    {
        for (const auto& f : u->m_Module.m_Functions)
        {
            if (f.m_AsyncFunction)
            {
                return true;
            }
        }
    }
    return false;
}
void CaptureUnitWarnings(const Program& prog, const Source& rootSrc, std::vector<std::vector<Diagnostic>>& outUnits,
                         std::vector<Diagnostic>& outExtra)
{
    const std::size_t k_N = prog.m_Units.size();
    outUnits.assign(k_N, {});
    outExtra.clear();
    std::unordered_map<std::string, std::size_t> unitOrder;
    unitOrder.reserve(k_N);
    for (std::size_t i = 0; i < k_N; ++i)
    {
        unitOrder.emplace(prog.m_Units[i]->m_Source->m_Path, i);
    }
    for (const auto& w : rootSrc.m_Warnings)
    {
        if (!w.m_Location || w.m_Location->m_File == rootSrc.m_Path)
        {
            if (k_N > 0)
            {
                outUnits[0].push_back(w);
            }
        }
        else
        {
            const auto k_It = unitOrder.find(w.m_Location->m_File);
            if (k_It != unitOrder.end())
            {
                outUnits[k_It->second].push_back(w);
            }
            else
            {
                outExtra.push_back(w);
            }
        }
    }
    for (std::size_t i = 1; i < k_N; ++i)
    {
        for (const auto& w : prog.m_Units[i]->m_Source->m_Warnings)
        {
            outUnits[i].push_back(w);
        }
    }
}

void CaptureBuildData(WarmProgramEntry& entry, const Program& program, WarmBuildData& data)
{
    if (data.m_Summaries)
    {
        for (std::size_t i = 0; i < program.m_Units.size(); ++i)
        {
            entry.m_UnitHadSkippedBodies[i] = data.m_Summaries->Skips(i) ? 1 : 0;
        }
    }
    entry.m_Secret = data.m_Secret;
    if (!data.m_UnitInputs.empty() && data.m_UnitInputs.size() == program.m_Units.size())
    {
        entry.m_UnitInputs = std::move(data.m_UnitInputs);
    }
    else
    {
        entry.m_UnitInputs.clear();
    }
    entry.m_SourceFingerprints = std::move(data.m_SourceFingerprints);
    entry.m_SourceDigests = std::move(data.m_SavedSourceDigests);
    if (program.m_InterfaceSurfaces)
    {
        entry.m_InterfaceSurfaceHashes = program.m_InterfaceSurfaces->m_Hashes;
        entry.m_InterfaceFingerprints = program.m_InterfaceSurfaces->m_InterfaceFingerprints;
        entry.m_UnitsByModule = program.m_InterfaceSurfaces->m_UnitsByModule;
    }
    entry.m_CachedSummaryReach = std::move(data.m_SummaryReach);
    if (data.m_Summaries && data.m_Summaries->m_SkippedUnits > 0 && !data.m_Summaries->m_Predict.empty())
    {
        auto bs = std::make_unique<BodySummaries>();
        bs->m_Predict = data.m_Summaries->m_Predict;
        entry.m_CachedBodySummaries = std::move(bs);
    }
    else
    {
        entry.m_CachedBodySummaries.reset();
    }
}

void RefreshHashes(WarmProgramEntry& entry, const WarmBuildData& data, std::size_t u)
{
    if (!data.m_UnitInputs.empty() && u < data.m_UnitInputs.size() && u < entry.m_UnitInputs.size())
    {
        entry.m_UnitInputs[u] = data.m_UnitInputs[u];
    }
    if (u < data.m_SourceFingerprints.size() && u < entry.m_SourceFingerprints.size())
    {
        entry.m_SourceFingerprints[u] = data.m_SourceFingerprints[u];
    }
    if (entry.m_Secret == data.m_Secret && u < data.m_SavedSourceDigests.size() && u < entry.m_SourceDigests.size())
    {
        entry.m_SourceDigests[u] = data.m_SavedSourceDigests[u];
    }
}

void RefreshRootSurface(WarmProgramEntry& entry, const Program& program)
{
    if (!entry.m_InterfaceSurfaceHashes.empty())
    {
        if (program.m_InterfaceSurfaces && !program.m_InterfaceSurfaces->m_Hashes.empty())
        {
            entry.m_InterfaceSurfaceHashes[0] = program.m_InterfaceSurfaces->m_Hashes[0];
        }
        else
        {
            entry.m_InterfaceSurfaceHashes[0].clear();
        }
        if (!entry.m_InterfaceFingerprints.empty())
        {
            if (program.m_InterfaceSurfaces && !program.m_InterfaceSurfaces->m_InterfaceFingerprints.empty())
            {
                entry.m_InterfaceFingerprints[0] = program.m_InterfaceSurfaces->m_InterfaceFingerprints[0];
            }
            else
            {
                entry.m_InterfaceFingerprints[0] = {};
            }
        }
    }
}

auto RefreshDirtyUnits(WarmProgramEntry& entry, const Program& program, const WarmRecheck& warm,
                       const WarmBuildData* build) -> bool
{
    for (const std::size_t k_U : warm.m_DirtyUnits)
    {
        if (k_U >= 1 && k_U - 1 < entry.m_NonRootStamps.size())
        {
            if (!DaemonCaptureSingleWarmStamp(*program.m_Units[k_U], SourceSizeLimit(), entry.m_NonRootStamps[k_U - 1]))
            {
                return false;
            }
            if (k_U < entry.m_UnitHadSkippedBodies.size() && !UnitHasSkippedBody(*program.m_Units[k_U]))
            {
                entry.m_UnitHadSkippedBodies[k_U] = 0;
            }
        }
        if (build)
        {
            RefreshHashes(entry, *build, k_U);
        }
    }
    if (build && warm.m_RootDirty)
    {
        RefreshRootSurface(entry, program);
    }
    return true;
}
} // namespace

void StoreWarmProgram(WarmRecheck& warm, Source& source, Program& program, WarmBuildData* build)
{
    if (DaemonIsRequestCancelled())
    {
        warm.m_Cached.reset();
        warm.m_Pin.Release();
        return;
    }
    if (!warm.m_Eligible || warm.m_Key.empty() || program.m_Units.size() <= 1 || !program.m_PhasesComplete ||
        !program.m_BorrowsChecked || HasAsyncFrames(program))
    {
        warm.m_Pin.Release();
        return;
    }
    auto entry = warm.m_Cached ? std::move(warm.m_Cached) : std::make_unique<WarmProgramEntry>();
    entry->m_ContextKey = warm.m_Key;
    if (warm.m_Reused)
    {
        if (!RefreshDirtyUnits(*entry, program, warm, build))
        {
            warm.m_Pin.Release();
            return;
        }
    }
    else
    {
        if (!DaemonCaptureWarmNonRootStamps(program, SourceSizeLimit(), entry->m_NonRootStamps))
        {
            warm.m_Pin.Release();
            return;
        }
        entry->m_UniqueProbes = UniqueInputProbes(program);
        entry->m_UnitHadSkippedBodies.assign(program.m_Units.size(), 0);
        if (build)
        {
            CaptureBuildData(*entry, program, *build);
        }
        CaptureUnitWarnings(program, source, entry->m_UnitWarnings, entry->m_ExtraNonRootWarnings);
    }
    program.m_BodySummaries = nullptr;
    entry->m_RootStubbed = false;
    entry->m_RootSource = std::make_unique<Source>(std::move(source));
    entry->m_Program = std::make_unique<Program>(std::move(program));
    entry->m_Program->m_Units[0]->m_Source = entry->m_RootSource.get();
    WarmProgramLease lease;
    lease.m_ContextKey = warm.m_Key;
    lease.m_Generation = warm.m_Generation;
    lease.m_Entry = std::move(entry);
    lease.m_Pin = std::move(warm.m_Pin);
    (void)DaemonPublishWarmProgram(std::move(lease));
}
} // namespace Agni
