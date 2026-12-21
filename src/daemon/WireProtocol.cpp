#include "daemon/WireProtocol.hpp"

#include "compiler_identity.hpp"

#include <array>
#include <cstring>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace Agni
{
namespace DaemonInternal
{

void AppendU8(std::string& out, uint8_t v)
{
    out.push_back(static_cast<char>(v));
}

void AppendU32(std::string& out, uint32_t v)
{
    const std::array<char, 4> k_Buf = {
        static_cast<char>(static_cast<unsigned char>(v & 0xFFU)),
        static_cast<char>(static_cast<unsigned char>((v >> 8U) & 0xFFU)),
        static_cast<char>(static_cast<unsigned char>((v >> 16U) & 0xFFU)),
        static_cast<char>(static_cast<unsigned char>((v >> 24U) & 0xFFU)),
    };
    out.append(k_Buf.data(), k_Buf.size());
}

void AppendI32(std::string& out, int32_t v)
{
    AppendU32(out, static_cast<uint32_t>(v));
}

void AppendU64(std::string& out, uint64_t v)
{
    for (unsigned shift = 0; shift < 64; shift += 8)
    {
        out.push_back(static_cast<char>((v >> shift) & 0xFFU));
    }
}

auto AppendStr(std::string& out, std::string_view s, size_t maxTotal) -> bool
{
    if (s.size() > maxTotal || out.size() + 4 > maxTotal || s.size() > maxTotal - out.size() - 4)
    {
        return false;
    }
    AppendU32(out, static_cast<uint32_t>(s.size()));
    out.append(s.data(), s.size());
    return true;
}

auto ValidMsgType(uint32_t raw) -> bool
{
    return raw >= static_cast<uint32_t>(DaemonMsgType::StatusReq) &&
           raw <= static_cast<uint32_t>(DaemonMsgType::CompileResp);
}

auto AsciiIequals(std::string_view a, std::string_view b) -> bool
{
    if (a.size() != b.size())
    {
        return false;
    }
    for (size_t i = 0; i < a.size(); ++i)
    {
        const auto k_Ca = static_cast<unsigned char>(a[i]);
        const auto k_Cb = static_cast<unsigned char>(b[i]);
        const auto k_La = (k_Ca >= 'A' && k_Ca <= 'Z') ? static_cast<unsigned char>(k_Ca - 'A' + 'a') : k_Ca;
        const auto k_Lb = (k_Cb >= 'A' && k_Cb <= 'Z') ? static_cast<unsigned char>(k_Cb - 'A' + 'a') : k_Cb;
        if (k_La != k_Lb)
        {
            return false;
        }
    }
    return true;
}

auto AsciiIstartsWith(std::string_view s, std::string_view prefix) -> bool
{
    return s.size() >= prefix.size() && AsciiIequals(s.substr(0, prefix.size()), prefix);
}

} // namespace DaemonInternal

// --- Wire protocol implementation ---

using DaemonInternal::AppendI32;
using DaemonInternal::AppendStr;
using DaemonInternal::AppendU32;
using DaemonInternal::AppendU64;
using DaemonInternal::AppendU8;
using DaemonInternal::ValidMsgType;
using DaemonInternal::WireReader;

auto encode_daemon_frame(DaemonMsgType type, std::string_view payload) -> std::optional<std::string>
{
    if (payload.size() > daemon_max_frame_bytes)
    {
        return std::nullopt;
    }
    std::string out;
    out.reserve(daemon_header_bytes + payload.size());
    out.append(daemon_magic, sizeof(daemon_magic));
    AppendU32(out, daemon_protocol_version);
    AppendU32(out, static_cast<uint32_t>(type));
    AppendU32(out, static_cast<uint32_t>(payload.size()));
    out.append(payload.data(), payload.size());
    return out;
}

auto decode_daemon_frame(std::string_view bytes, DaemonFrame& out) -> bool
{
    if (bytes.size() < daemon_header_bytes)
    {
        return false;
    }
    if (std::memcmp(bytes.data(), daemon_magic, sizeof(daemon_magic)) != 0)
    {
        return false;
    }
    WireReader r(bytes.substr(8, 12));
    uint32_t ver = 0;
    uint32_t typeRaw = 0;
    uint32_t payloadLen = 0;
    if (!r.ReadU32(ver) || !r.ReadU32(typeRaw) || !r.ReadU32(payloadLen))
    {
        return false;
    }
    if (ver != daemon_protocol_version || !ValidMsgType(typeRaw) || payloadLen > daemon_max_frame_bytes ||
        bytes.size() != daemon_header_bytes + static_cast<size_t>(payloadLen))
    {
        return false;
    }
    out.version = ver;
    out.type = static_cast<DaemonMsgType>(typeRaw);
    out.payload.assign(bytes.data() + daemon_header_bytes, payloadLen);
    return true;
}

auto encode_status_resp(const DaemonStatus& status) -> std::optional<std::string>
{
    if (status.build_id.size() > daemon_max_frame_bytes || status.endpoint.size() > daemon_max_frame_bytes ||
        56 + status.build_id.size() + status.endpoint.size() > daemon_max_frame_bytes)
    {
        return std::nullopt;
    }
    std::string out;
    out.reserve(56 + status.build_id.size() + status.endpoint.size());
    AppendU64(out, status.pid);
    AppendU64(out, status.uptime_secs);
    AppendU64(out, status.requests_served);
    AppendU64(out, status.rss_mib);
    AppendU64(out, status.cache_entries);
    if (!AppendStr(out, status.build_id, daemon_max_frame_bytes) ||
        !AppendStr(out, status.endpoint, daemon_max_frame_bytes))
    {
        return std::nullopt;
    }
    AppendU64(out, status.daemon_snapshot_mem_hit);
    return out;
}

auto decode_status_resp(std::string_view payload, DaemonStatus& out) -> bool
{
    if (payload.size() > daemon_max_frame_bytes)
    {
        return false;
    }
    WireReader r(payload);
    DaemonStatus parsed;
    if (!r.ReadU64(parsed.pid) || !r.ReadU64(parsed.uptime_secs) || !r.ReadU64(parsed.requests_served) ||
        !r.ReadU64(parsed.rss_mib) || !r.ReadU64(parsed.cache_entries) || !r.ReadStr(parsed.build_id) ||
        !r.ReadStr(parsed.endpoint))
    {
        return false;
    }
    if (!r.AtEnd())
    {
        if (!r.ReadU64(parsed.daemon_snapshot_mem_hit) || !r.AtEnd())
        {
            return false;
        }
    }
    out = std::move(parsed);
    return true;
}

auto encode_stop_resp(bool ok) -> std::optional<std::string>
{
    std::string out;
    AppendU8(out, ok ? 1 : 0);
    return out;
}

auto decode_stop_resp(std::string_view payload, bool& okOut) -> bool
{
    WireReader r(payload);
    bool ok = false;
    if (!r.ReadBool(ok) || !r.AtEnd())
    {
        return false;
    }
    okOut = ok;
    return true;
}

auto encode_compile_req(const DaemonCompileReq& req) -> std::optional<std::string>
{
    if (!valid_compiler_id(req.build_id) || req.argv.size() > daemon_max_argv_count ||
        req.env.size() > daemon_max_env_count)
    {
        return std::nullopt;
    }
    std::string out = req.build_id;
    if (!AppendStr(out, req.cwd, daemon_max_frame_bytes))
    {
        return std::nullopt;
    }
    if (out.size() + 4 > daemon_max_frame_bytes)
    {
        return std::nullopt;
    }
    AppendU32(out, static_cast<uint32_t>(req.argv.size()));
    for (const auto& arg : req.argv)
    {
        if (!AppendStr(out, arg, daemon_max_frame_bytes))
        {
            return std::nullopt;
        }
    }
    if (out.size() + 4 > daemon_max_frame_bytes)
    {
        return std::nullopt;
    }
    AppendU32(out, static_cast<uint32_t>(req.env.size()));
    for (const auto& [k_K, k_V] : req.env)
    {
        if (!AppendStr(out, k_K, daemon_max_frame_bytes) || !AppendStr(out, k_V, daemon_max_frame_bytes))
        {
            return std::nullopt;
        }
    }
    if (out.size() + 3 > daemon_max_frame_bytes)
    {
        return std::nullopt;
    }
    AppendU8(out, req.stdin_tty ? 1 : 0);
    AppendU8(out, req.stdout_tty ? 1 : 0);
    AppendU8(out, req.stderr_tty ? 1 : 0);
    return out;
}

auto decode_compile_req(std::string_view payload, DaemonCompileReq& out) -> bool
{
    const auto k_Id = payload.substr(0, compiler_id_size);
    if (payload.size() > daemon_max_frame_bytes || !valid_compiler_id(k_Id))
    {
        return false;
    }
    WireReader r(payload.substr(compiler_id_size));
    DaemonCompileReq parsed;
    parsed.build_id = k_Id;
    if (!r.ReadStr(parsed.cwd))
    {
        return false;
    }
    uint32_t argc = 0;
    if (!r.ReadU32(argc) || argc > daemon_max_argv_count || argc > r.Remaining() / 4)
    {
        return false;
    }
    parsed.argv.reserve(argc);
    for (uint32_t i = 0; i < argc; ++i)
    {
        std::string arg;
        if (!r.ReadStr(arg))
        {
            return false;
        }
        parsed.argv.push_back(std::move(arg));
    }
    uint32_t envc = 0;
    if (!r.ReadU32(envc) || envc > daemon_max_env_count || envc > r.Remaining() / 8)
    {
        return false;
    }
    parsed.env.reserve(envc);
    for (uint32_t i = 0; i < envc; ++i)
    {
        std::string k;
        std::string v;
        if (!r.ReadStr(k) || !r.ReadStr(v))
        {
            return false;
        }
        parsed.env.emplace_back(std::move(k), std::move(v));
    }
    if (!r.ReadBool(parsed.stdin_tty) || !r.ReadBool(parsed.stdout_tty) || !r.ReadBool(parsed.stderr_tty) || !r.AtEnd())
    {
        return false;
    }
    out = std::move(parsed);
    return true;
}

auto encode_compile_resp(const DaemonCompileResp& resp) -> std::optional<std::string>
{
    std::string out;
    const size_t k_Approx = 4 + 4 + resp.stdout_bytes.size() + 4 + resp.stderr_bytes.size() + 1 + 24;
    if (k_Approx > daemon_max_frame_bytes)
    {
        return std::nullopt;
    }
    out.reserve(k_Approx);
    AppendI32(out, resp.exit_code);
    if (!AppendStr(out, resp.stdout_bytes, daemon_max_frame_bytes) ||
        !AppendStr(out, resp.stderr_bytes, daemon_max_frame_bytes))
    {
        return std::nullopt;
    }
    if (out.size() + 25 > daemon_max_frame_bytes)
    {
        return std::nullopt;
    }
    AppendU8(out, resp.daemon_hit ? 1 : 0);
    AppendU64(out, resp.rss_mib);
    AppendU64(out, resp.requests_served);
    AppendU64(out, resp.cache_entries);
    return out;
}

auto decode_compile_resp(std::string_view payload, DaemonCompileResp& out) -> bool
{
    if (payload.size() > daemon_max_frame_bytes)
    {
        return false;
    }
    WireReader r(payload);
    DaemonCompileResp parsed;
    if (!r.ReadI32(parsed.exit_code) || !r.ReadStr(parsed.stdout_bytes) || !r.ReadStr(parsed.stderr_bytes) ||
        !r.ReadBool(parsed.daemon_hit) || !r.ReadU64(parsed.rss_mib) || !r.ReadU64(parsed.requests_served) ||
        !r.ReadU64(parsed.cache_entries) || !r.AtEnd())
    {
        return false;
    }
    out = std::move(parsed);
    return true;
}

} // namespace Agni
