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

namespace Agni {
namespace fs = std::filesystem;

namespace {

using daemon_internal::send_rpc;

bool daemon_send_stop_once(std::string_view build_id, const fs::path& compiler_exe,
                           uint32_t pool_slot) {
    const std::string addr = daemon_endpoint_address(build_id, compiler_exe, pool_slot);
    if (addr.empty()) {
        return false;
    }
    const auto req = encode_daemon_frame(DaemonMsgType::StopReq, {});
    if (!req) {
        return false;
    }
    DaemonFrame resp;
    bool not_found = false;
    if (!send_rpc(addr, *req, resp, daemon_connect_timeout_ms, not_found) ||
        resp.type != DaemonMsgType::StopResp) {
        return false;
    }
    bool ok = false;
    return decode_stop_resp(resp.payload, ok) && ok;
}

void wait_endpoint_gone(std::string_view build_id, const fs::path& compiler_exe, uint32_t pool_slot,
                        uint32_t max_wait_ms) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(max_wait_ms);
    while (std::chrono::steady_clock::now() < deadline) {
        if (!daemon_query_status(build_id, compiler_exe, pool_slot)) {
            return;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
}

} // namespace

// --- Client operations ---

std::optional<DaemonStatus> daemon_query_status(std::string_view build_id,
                                                const fs::path& compiler_exe, uint32_t pool_slot) {
    const std::string addr = daemon_endpoint_address(build_id, compiler_exe, pool_slot);
    if (addr.empty()) {
        return std::nullopt;
    }
    const auto req = encode_daemon_frame(DaemonMsgType::StatusReq, {});
    if (!req) {
        return std::nullopt;
    }
    DaemonFrame resp;
    bool not_found = false;
    if (!send_rpc(addr, *req, resp, daemon_connect_timeout_ms, not_found) ||
        resp.type != DaemonMsgType::StatusResp) {
        return std::nullopt;
    }
    DaemonStatus status;
    if (!decode_status_resp(resp.payload, status)) {
        return std::nullopt;
    }
    return status;
}

std::vector<DaemonWorkerStatus> daemon_query_all_status(std::string_view build_id,
                                                        const fs::path& compiler_exe) {
    std::vector<DaemonWorkerStatus> active;
    active.reserve(daemon_max_pool_workers);
    for (uint32_t slot = 0; slot < daemon_max_pool_workers; ++slot) {
        if (auto st = daemon_query_status(build_id, compiler_exe, slot)) {
            active.push_back(DaemonWorkerStatus{slot, std::move(*st)});
        }
    }
    return active;
}

bool daemon_request_stop(std::string_view build_id, const fs::path& compiler_exe,
                         uint32_t pool_slot) {
    if (!daemon_send_stop_once(build_id, compiler_exe, pool_slot)) {
        return false;
    }
    wait_endpoint_gone(build_id, compiler_exe, pool_slot, 500);
    return true;
}

uint32_t daemon_request_stop_all(std::string_view build_id, const fs::path& compiler_exe) {
    std::vector<uint32_t> stopped_slots;
    for (uint32_t slot = 0; slot < daemon_max_pool_workers; ++slot) {
        if (daemon_send_stop_once(build_id, compiler_exe, slot)) {
            stopped_slots.push_back(slot);
        }
    }
    for (const uint32_t slot : stopped_slots) {
        wait_endpoint_gone(build_id, compiler_exe, slot, 500);
    }
    return static_cast<uint32_t>(stopped_slots.size());
}

bool daemon_try_compile(std::string_view build_id, const fs::path& compiler_exe,
                        DaemonCompileReq req, DaemonCompileResp& resp, bool auto_spawn,
                        uint32_t pool_slot) {
    if (!valid_compiler_id(build_id)) {
        return false;
    }
    req.build_id = build_id;
    const uint32_t clamped_slot = pool_slot < daemon_max_pool_workers ? pool_slot : 0;
    const std::string addr = daemon_endpoint_address(build_id, compiler_exe, clamped_slot);
    if (addr.empty()) {
        return false;
    }
    const auto payload = encode_compile_req(req);
    if (!payload) {
        return false;
    }
    const auto frame = encode_daemon_frame(DaemonMsgType::CompileReq, *payload);
    if (!frame) {
        return false;
    }

    DaemonFrame raw_resp;
    bool not_found = false;
    if (!send_rpc(addr, *frame, raw_resp, daemon_compile_connect_timeout_ms, not_found)) {
        if (!not_found || !auto_spawn) {
            return false;
        }
        {
            static std::array<std::mutex, daemon_max_pool_workers> slot_spawn_mu;
            const std::lock_guard<std::mutex> lock(slot_spawn_mu[clamped_slot]);
            if (!daemon_start_detached(compiler_exe, build_id, std::nullopt, std::nullopt,
                                       clamped_slot)) {
                return false;
            }
        }
        not_found = false;
        if (!send_rpc(addr, *frame, raw_resp, daemon_compile_connect_timeout_ms, not_found)) {
            return false;
        }
    }
    if (raw_resp.type != DaemonMsgType::CompileResp) {
        return false;
    }
    return decode_compile_resp(raw_resp.payload, resp);
}

std::string format_daemon_status_json(const std::vector<DaemonWorkerStatus>& workers,
                                      std::string_view build_id,
                                      std::string_view primary_endpoint) {
    std::ostringstream oss;
    if (workers.empty()) {
        oss << "{\"status\":\"stopped\",\"build_id\":" << Agni::Support::JsonString(build_id)
            << ",\"endpoint\":" << Agni::Support::JsonString(primary_endpoint)
            << ",\"active_workers\":0,\"workers\":[]}\n";
        return oss.str();
    }
    const DaemonWorkerStatus* primary = &workers.front();
    uint64_t total_requests = 0;
    uint64_t total_snapshot_mem_hits = 0;
    for (const auto& w : workers) {
        total_requests += w.status.requests_served;
        total_snapshot_mem_hits += w.status.daemon_snapshot_mem_hit;
        if (w.slot == 0) {
            primary = &w;
        }
    }
    const auto& s = primary->status;
    oss << "{\"status\":\"running\",\"pid\":" << s.pid << ",\"uptime_secs\":" << s.uptime_secs
        << ",\"requests_served\":" << s.requests_served
        << ",\"total_requests_served\":" << total_requests << ",\"rss_mib\":" << s.rss_mib
        << ",\"cache_entries\":" << s.cache_entries
        << ",\"daemon_snapshot_mem_hit\":" << total_snapshot_mem_hits
        << ",\"build_id\":" << Agni::Support::JsonString(s.build_id)
        << ",\"endpoint\":" << Agni::Support::JsonString(s.endpoint) << ",\"active_workers\":" << workers.size()
        << ",\"workers\":[";
    for (size_t i = 0; i < workers.size(); ++i) {
        const auto& w = workers[i];
        if (i > 0) {
            oss << ',';
        }
        oss << "{\"slot\":" << w.slot << ",\"pid\":" << w.status.pid
            << ",\"uptime_secs\":" << w.status.uptime_secs
            << ",\"requests_served\":" << w.status.requests_served
            << ",\"rss_mib\":" << w.status.rss_mib
            << ",\"cache_entries\":" << w.status.cache_entries
            << ",\"daemon_snapshot_mem_hit\":" << w.status.daemon_snapshot_mem_hit
            << ",\"endpoint\":" << Agni::Support::JsonString(w.status.endpoint) << '}';
    }
    oss << "]}\n";
    return oss.str();
}

std::string format_daemon_status_human(const std::vector<DaemonWorkerStatus>& workers) {
    std::ostringstream oss;
    if (workers.empty()) {
        oss << "Daemon status: stopped\n";
        return oss.str();
    }
    const DaemonWorkerStatus* primary = &workers.front();
    uint64_t total_requests = 0;
    for (const auto& w : workers) {
        total_requests += w.status.requests_served;
        if (w.slot == 0) {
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
    if (workers.size() > 1) {
        oss << "  total_requests:  " << total_requests << '\n';
        for (const auto& w : workers) {
            oss << "  worker " << w.slot << ": pid=" << w.status.pid
                << " requests=" << w.status.requests_served << " rss_mib=" << w.status.rss_mib
                << " cache_entries=" << w.status.cache_entries << '\n';
        }
    }
    return oss.str();
}

} // namespace Agni
