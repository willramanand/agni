#include "Daemon.hpp"
#include "daemon/Transport.hpp"

#include "CompilerIdentity.hpp"
#include "support/json_escape/JsonEscape.hpp"

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace Agni
{
namespace Fs = std::filesystem;

namespace
{

using DaemonInternal::SendRpc;

auto DaemonSendStopOnce(std::string_view buildId, const Fs::path& compilerExe, uint32_t poolSlot) -> bool
{
    const std::string k_Addr = DaemonEndpointAddress(buildId, compilerExe, poolSlot);
    if (k_Addr.empty())
    {
        return false;
    }
    const auto k_Req = EncodeDaemonFrame(DaemonMsgType::StopReq, {});
    if (!k_Req)
    {
        return false;
    }
    DaemonFrame resp;
    bool notFound = false;
    if (!SendRpc(k_Addr, *k_Req, resp, k_DaemonConnectTimeoutMs, notFound) || resp.m_Type != DaemonMsgType::StopResp)
    {
        return false;
    }
    bool ok = false;
    return DecodeStopResp(resp.m_Payload, ok) && ok;
}

void WaitEndpointGone(std::string_view buildId, const Fs::path& compilerExe, uint32_t poolSlot, uint32_t maxWaitMs)
{
    const auto k_Deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(maxWaitMs);
    while (std::chrono::steady_clock::now() < k_Deadline)
    {
        if (!DaemonQueryStatus(buildId, compilerExe, poolSlot))
        {
            return;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
}

void WriteBudgetJson(std::ostringstream& oss, const DaemonStatus& s)
{
    if (s.m_BudgetDetailJson.size() >= 2 && s.m_BudgetDetailJson.front() == '{' && s.m_BudgetDetailJson.back() == '}')
    {
        oss << s.m_BudgetDetailJson;
        return;
    }
    oss << "{\"profile\":" << Agni::Support::JsonString(s.m_BudgetProfile)
        << ",\"source\":" << Agni::Support::JsonString(s.m_BudgetSource)
        << ",\"mode\":" << Agni::Support::JsonString(s.m_BudgetMode)
        << ",\"combined_target_bytes\":" << s.m_BudgetCombinedBytes
        << ",\"worker_target_bytes\":" << s.m_BudgetWorkerBytes << ",\"retained_bytes\":" << s.m_RetainedBytes
        << ",\"pinned_bytes\":" << s.m_PinnedBytes << ",\"pinned_count\":" << s.m_PinnedCount
        << ",\"peak_transient_bytes\":" << s.m_PeakTransientBytes << ",\"trims\":" << s.m_Trims
        << ",\"evictions\":" << s.m_Evictions << ",\"admit_blocked\":" << s.m_AdmitBlocked
        << ",\"stale_publish_suppressed\":" << s.m_StalePublishSuppressed << ",\"cancellations\":" << s.m_Cancellations
        << '}';
}

} // namespace

// --- Client operations ---

auto DaemonQueryStatus(std::string_view buildId, const Fs::path& compilerExe, uint32_t poolSlot)
    -> std::optional<DaemonStatus>
{
    const std::string k_Addr = DaemonEndpointAddress(buildId, compilerExe, poolSlot);
    if (k_Addr.empty())
    {
        return std::nullopt;
    }
    const auto k_Req = EncodeDaemonFrame(DaemonMsgType::StatusReq, {});
    if (!k_Req)
    {
        return std::nullopt;
    }
    DaemonFrame resp;
    bool notFound = false;
    if (!SendRpc(k_Addr, *k_Req, resp, k_DaemonConnectTimeoutMs, notFound) || resp.m_Type != DaemonMsgType::StatusResp)
    {
        return std::nullopt;
    }
    DaemonStatus status;
    if (!DecodeStatusResp(resp.m_Payload, status))
    {
        return std::nullopt;
    }
    return status;
}

auto DaemonQueryAllStatus(std::string_view buildId, const Fs::path& compilerExe) -> std::vector<DaemonWorkerStatus>
{
    std::vector<DaemonWorkerStatus> active;
    active.reserve(k_DaemonMaxPoolWorkers);
    for (uint32_t slot = 0; slot < k_DaemonMaxPoolWorkers; ++slot)
    {
        if (auto st = DaemonQueryStatus(buildId, compilerExe, slot))
        {
            active.push_back(DaemonWorkerStatus{slot, std::move(*st)});
        }
    }
    return active;
}

auto DaemonRequestStop(std::string_view buildId, const Fs::path& compilerExe, uint32_t poolSlot) -> bool
{
    if (!DaemonSendStopOnce(buildId, compilerExe, poolSlot))
    {
        return false;
    }
    WaitEndpointGone(buildId, compilerExe, poolSlot, 500);
    return true;
}

auto DaemonRequestStopAll(std::string_view buildId, const Fs::path& compilerExe) -> uint32_t
{
    std::vector<uint32_t> stoppedSlots;
    for (uint32_t slot = 0; slot < k_DaemonMaxPoolWorkers; ++slot)
    {
        if (DaemonSendStopOnce(buildId, compilerExe, slot))
        {
            stoppedSlots.push_back(slot);
        }
    }
    for (const uint32_t k_Slot : stoppedSlots)
    {
        WaitEndpointGone(buildId, compilerExe, k_Slot, 500);
    }
    return static_cast<uint32_t>(stoppedSlots.size());
}

auto DaemonTryCompile(std::string_view buildId, const Fs::path& compilerExe, DaemonCompileReq req,
                      DaemonCompileResp& resp, bool autoSpawn, uint32_t poolSlot) -> bool
{
    if (!ValidCompilerId(buildId))
    {
        return false;
    }
    req.m_BuildId = buildId;
    const uint32_t k_ClampedSlot = poolSlot < k_DaemonMaxPoolWorkers ? poolSlot : 0;
    const std::string k_Addr = DaemonEndpointAddress(buildId, compilerExe, k_ClampedSlot);
    if (k_Addr.empty())
    {
        return false;
    }
    const auto k_Payload = EncodeCompileReq(req);
    if (!k_Payload)
    {
        return false;
    }
    const auto k_Frame = EncodeDaemonFrame(DaemonMsgType::CompileReq, *k_Payload);
    if (!k_Frame)
    {
        return false;
    }

    DaemonFrame rawResp;
    bool notFound = false;
    if (!SendRpc(k_Addr, *k_Frame, rawResp, k_DaemonCompileConnectTimeoutMs, notFound))
    {
        if (!notFound || !autoSpawn)
        {
            return false;
        }
        {
            static std::array<std::mutex, k_DaemonMaxPoolWorkers> slotSpawnMu;
            const std::lock_guard<std::mutex> k_Lock(slotSpawnMu[k_ClampedSlot]);
            if (!DaemonStartDetached(compilerExe, buildId, std::nullopt, std::nullopt, k_ClampedSlot))
            {
                return false;
            }
        }
        notFound = false;
        if (!SendRpc(k_Addr, *k_Frame, rawResp, k_DaemonCompileConnectTimeoutMs, notFound))
        {
            return false;
        }
    }
    if (rawResp.m_Type != DaemonMsgType::CompileResp)
    {
        return false;
    }
    return DecodeCompileResp(rawResp.m_Payload, resp);
}

auto FormatDaemonStatusJson(const std::vector<DaemonWorkerStatus>& workers, std::string_view buildId,
                            std::string_view primaryEndpoint) -> std::string
{
    std::ostringstream oss;
    if (workers.empty())
    {
        oss << "{\"status\":\"stopped\",\"build_id\":" << Agni::Support::JsonString(buildId)
            << ",\"endpoint\":" << Agni::Support::JsonString(primaryEndpoint)
            << ",\"active_workers\":0,\"workers\":[]}\n";
        return oss.str();
    }
    const DaemonWorkerStatus* primary = &workers.front();
    uint64_t totalRequests = 0;
    uint64_t totalSnapshotMemHits = 0;
    for (const auto& w : workers)
    {
        totalRequests += w.m_Status.m_RequestsServed;
        totalSnapshotMemHits += w.m_Status.m_DaemonSnapshotMemHit;
        if (w.m_Slot == 0)
        {
            primary = &w;
        }
    }
    const auto& s = primary->m_Status;
    oss << "{\"status\":\"running\",\"pid\":" << s.m_Pid << ",\"uptime_secs\":" << s.m_UptimeSecs
        << ",\"requests_served\":" << s.m_RequestsServed << ",\"total_requests_served\":" << totalRequests
        << ",\"rss_mib\":" << s.m_RssMib << ",\"cache_entries\":" << s.m_CacheEntries
        << ",\"daemon_snapshot_mem_hit\":" << totalSnapshotMemHits
        << ",\"build_id\":" << Agni::Support::JsonString(s.m_BuildId)
        << ",\"endpoint\":" << Agni::Support::JsonString(s.m_Endpoint) << ",\"budget\":";
    WriteBudgetJson(oss, s);
    oss << ",\"active_workers\":" << workers.size() << ",\"workers\":[";
    for (size_t i = 0; i < workers.size(); ++i)
    {
        const auto& w = workers[i];
        if (i > 0)
        {
            oss << ',';
        }
        oss << "{\"slot\":" << w.m_Slot << ",\"pid\":" << w.m_Status.m_Pid
            << ",\"uptime_secs\":" << w.m_Status.m_UptimeSecs << ",\"requests_served\":" << w.m_Status.m_RequestsServed
            << ",\"rss_mib\":" << w.m_Status.m_RssMib << ",\"cache_entries\":" << w.m_Status.m_CacheEntries
            << ",\"daemon_snapshot_mem_hit\":" << w.m_Status.m_DaemonSnapshotMemHit
            << ",\"endpoint\":" << Agni::Support::JsonString(w.m_Status.m_Endpoint) << ",\"budget\":";
        WriteBudgetJson(oss, w.m_Status);
        oss << '}';
    }
    oss << "]}\n";
    return oss.str();
}

auto FormatDaemonStatusHuman(const std::vector<DaemonWorkerStatus>& workers) -> std::string
{
    std::ostringstream oss;
    if (workers.empty())
    {
        oss << "Daemon status: stopped\n";
        return oss.str();
    }
    const DaemonWorkerStatus* primary = &workers.front();
    uint64_t totalRequests = 0;
    for (const auto& w : workers)
    {
        totalRequests += w.m_Status.m_RequestsServed;
        if (w.m_Slot == 0)
        {
            primary = &w;
        }
    }
    const auto& s = primary->m_Status;
    oss << "Daemon status: running\n"
        << "  pid:             " << s.m_Pid << '\n'
        << "  uptime_secs:     " << s.m_UptimeSecs << '\n'
        << "  requests_served: " << s.m_RequestsServed << '\n'
        << "  rss_mib:         " << s.m_RssMib << '\n'
        << "  cache_entries:   " << s.m_CacheEntries << '\n'
        << "  snapshot_hits:   " << s.m_DaemonSnapshotMemHit << '\n'
        << "  build_id:        " << s.m_BuildId << '\n'
        << "  endpoint:        " << s.m_Endpoint << '\n'
        << "  active_workers:  " << workers.size() << '\n';
    if (s.m_BudgetWorkerBytes > 0)
    {
        oss << "  budget_profile:  " << (s.m_BudgetProfile.empty() ? "unknown" : s.m_BudgetProfile) << " ("
            << (s.m_BudgetMode.empty() ? "unknown" : s.m_BudgetMode) << ", "
            << (s.m_BudgetSource.empty() ? "unknown" : s.m_BudgetSource) << ")\n"
            << "  budget_bytes:    " << s.m_BudgetWorkerBytes << " worker / " << s.m_BudgetCombinedBytes
            << " combined\n"
            << "  retained_bytes:  " << s.m_RetainedBytes << '\n'
            << "  pinned:          " << s.m_PinnedBytes << " bytes (" << s.m_PinnedCount << " active)\n"
            << "  evictions:       " << s.m_Evictions << " (trims=" << s.m_Trims << ", blocked=" << s.m_AdmitBlocked
            << ", stale_suppressed=" << s.m_StalePublishSuppressed << ", cancellations=" << s.m_Cancellations << ")\n";
    }
    if (workers.size() > 1)
    {
        oss << "  total_requests:  " << totalRequests << '\n';
        for (const auto& w : workers)
        {
            oss << "  worker " << w.m_Slot << ": pid=" << w.m_Status.m_Pid
                << " requests=" << w.m_Status.m_RequestsServed << " rss_mib=" << w.m_Status.m_RssMib
                << " cache_entries=" << w.m_Status.m_CacheEntries << '\n';
        }
    }
    return oss.str();
}

} // namespace Agni
