#include "daemon.hpp"
#include "daemon/Transport.hpp"

#include "compiler_identity.hpp"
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
    const std::string k_Addr = daemon_endpoint_address(buildId, compilerExe, poolSlot);
    if (k_Addr.empty())
    {
        return false;
    }
    const auto k_Req = encode_daemon_frame(DaemonMsgType::StopReq, {});
    if (!k_Req)
    {
        return false;
    }
    DaemonFrame resp;
    bool notFound = false;
    if (!SendRpc(k_Addr, *k_Req, resp, daemon_connect_timeout_ms, notFound) || resp.type != DaemonMsgType::StopResp)
    {
        return false;
    }
    bool ok = false;
    return decode_stop_resp(resp.payload, ok) && ok;
}

void WaitEndpointGone(std::string_view buildId, const Fs::path& compilerExe, uint32_t poolSlot, uint32_t maxWaitMs)
{
    const auto k_Deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(maxWaitMs);
    while (std::chrono::steady_clock::now() < k_Deadline)
    {
        if (!daemon_query_status(buildId, compilerExe, poolSlot))
        {
            return;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
}

} // namespace

// --- Client operations ---

auto daemon_query_status(std::string_view buildId, const Fs::path& compilerExe, uint32_t poolSlot)
    -> std::optional<DaemonStatus>
{
    const std::string k_Addr = daemon_endpoint_address(buildId, compilerExe, poolSlot);
    if (k_Addr.empty())
    {
        return std::nullopt;
    }
    const auto k_Req = encode_daemon_frame(DaemonMsgType::StatusReq, {});
    if (!k_Req)
    {
        return std::nullopt;
    }
    DaemonFrame resp;
    bool notFound = false;
    if (!SendRpc(k_Addr, *k_Req, resp, daemon_connect_timeout_ms, notFound) || resp.type != DaemonMsgType::StatusResp)
    {
        return std::nullopt;
    }
    DaemonStatus status;
    if (!decode_status_resp(resp.payload, status))
    {
        return std::nullopt;
    }
    return status;
}

auto daemon_query_all_status(std::string_view buildId, const Fs::path& compilerExe) -> std::vector<DaemonWorkerStatus>
{
    std::vector<DaemonWorkerStatus> active;
    active.reserve(daemon_max_pool_workers);
    for (uint32_t slot = 0; slot < daemon_max_pool_workers; ++slot)
    {
        if (auto st = daemon_query_status(buildId, compilerExe, slot))
        {
            active.push_back(DaemonWorkerStatus{slot, std::move(*st)});
        }
    }
    return active;
}

auto daemon_request_stop(std::string_view buildId, const Fs::path& compilerExe, uint32_t poolSlot) -> bool
{
    if (!DaemonSendStopOnce(buildId, compilerExe, poolSlot))
    {
        return false;
    }
    WaitEndpointGone(buildId, compilerExe, poolSlot, 500);
    return true;
}

auto daemon_request_stop_all(std::string_view buildId, const Fs::path& compilerExe) -> uint32_t
{
    std::vector<uint32_t> stoppedSlots;
    for (uint32_t slot = 0; slot < daemon_max_pool_workers; ++slot)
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

auto daemon_try_compile(std::string_view buildId, const Fs::path& compilerExe, DaemonCompileReq req,
                        DaemonCompileResp& resp, bool autoSpawn, uint32_t poolSlot) -> bool
{
    if (!valid_compiler_id(buildId))
    {
        return false;
    }
    req.build_id = buildId;
    const uint32_t k_ClampedSlot = poolSlot < daemon_max_pool_workers ? poolSlot : 0;
    const std::string k_Addr = daemon_endpoint_address(buildId, compilerExe, k_ClampedSlot);
    if (k_Addr.empty())
    {
        return false;
    }
    const auto k_Payload = encode_compile_req(req);
    if (!k_Payload)
    {
        return false;
    }
    const auto k_Frame = encode_daemon_frame(DaemonMsgType::CompileReq, *k_Payload);
    if (!k_Frame)
    {
        return false;
    }

    DaemonFrame rawResp;
    bool notFound = false;
    if (!SendRpc(k_Addr, *k_Frame, rawResp, daemon_compile_connect_timeout_ms, notFound))
    {
        if (!notFound || !autoSpawn)
        {
            return false;
        }
        {
            static std::array<std::mutex, daemon_max_pool_workers> slotSpawnMu;
            const std::lock_guard<std::mutex> k_Lock(slotSpawnMu[k_ClampedSlot]);
            if (!daemon_start_detached(compilerExe, buildId, std::nullopt, std::nullopt, k_ClampedSlot))
            {
                return false;
            }
        }
        notFound = false;
        if (!SendRpc(k_Addr, *k_Frame, rawResp, daemon_compile_connect_timeout_ms, notFound))
        {
            return false;
        }
    }
    if (rawResp.type != DaemonMsgType::CompileResp)
    {
        return false;
    }
    return decode_compile_resp(rawResp.payload, resp);
}

auto format_daemon_status_json(const std::vector<DaemonWorkerStatus>& workers, std::string_view buildId,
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
        totalRequests += w.status.requests_served;
        totalSnapshotMemHits += w.status.daemon_snapshot_mem_hit;
        if (w.slot == 0)
        {
            primary = &w;
        }
    }
    const auto& s = primary->status;
    oss << "{\"status\":\"running\",\"pid\":" << s.pid << ",\"uptime_secs\":" << s.uptime_secs
        << ",\"requests_served\":" << s.requests_served << ",\"total_requests_served\":" << totalRequests
        << ",\"rss_mib\":" << s.rss_mib << ",\"cache_entries\":" << s.cache_entries
        << ",\"daemon_snapshot_mem_hit\":" << totalSnapshotMemHits
        << ",\"build_id\":" << Agni::Support::JsonString(s.build_id)
        << ",\"endpoint\":" << Agni::Support::JsonString(s.endpoint) << ",\"active_workers\":" << workers.size()
        << ",\"workers\":[";
    for (size_t i = 0; i < workers.size(); ++i)
    {
        const auto& w = workers[i];
        if (i > 0)
        {
            oss << ',';
        }
        oss << "{\"slot\":" << w.slot << ",\"pid\":" << w.status.pid << ",\"uptime_secs\":" << w.status.uptime_secs
            << ",\"requests_served\":" << w.status.requests_served << ",\"rss_mib\":" << w.status.rss_mib
            << ",\"cache_entries\":" << w.status.cache_entries
            << ",\"daemon_snapshot_mem_hit\":" << w.status.daemon_snapshot_mem_hit
            << ",\"endpoint\":" << Agni::Support::JsonString(w.status.endpoint) << '}';
    }
    oss << "]}\n";
    return oss.str();
}

auto format_daemon_status_human(const std::vector<DaemonWorkerStatus>& workers) -> std::string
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
        totalRequests += w.status.requests_served;
        if (w.slot == 0)
        {
            primary = &w;
        }
    }
    const auto& s = primary->status;
    oss << "Daemon status: running\n"
        << "  pid:             " << s.pid << '\n'
        << "  uptime_secs:     " << s.uptime_secs << '\n'
        << "  requests_served: " << s.requests_served << '\n'
        << "  rss_mib:         " << s.rss_mib << '\n'
        << "  cache_entries:   " << s.cache_entries << '\n'
        << "  snapshot_hits:   " << s.daemon_snapshot_mem_hit << '\n'
        << "  build_id:        " << s.build_id << '\n'
        << "  endpoint:        " << s.endpoint << '\n'
        << "  active_workers:  " << workers.size() << '\n';
    if (workers.size() > 1)
    {
        oss << "  total_requests:  " << totalRequests << '\n';
        for (const auto& w : workers)
        {
            oss << "  worker " << w.slot << ": pid=" << w.status.pid << " requests=" << w.status.requests_served
                << " rss_mib=" << w.status.rss_mib << " cache_entries=" << w.status.cache_entries << '\n';
        }
    }
    return oss.str();
}

} // namespace Agni
