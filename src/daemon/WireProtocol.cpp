#include "daemon/WireProtocol.hpp"

#include "CompilerIdentity.hpp"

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

auto EncodeDaemonFrame(DaemonMsgType type, std::string_view payload) -> std::optional<std::string>
{
    if (payload.size() > k_DaemonMaxFrameBytes)
    {
        return std::nullopt;
    }
    std::string out;
    out.reserve(k_DaemonHeaderBytes + payload.size());
    out.append(k_DaemonMagic, sizeof(k_DaemonMagic));
    AppendU32(out, k_DaemonProtocolVersion);
    AppendU32(out, static_cast<uint32_t>(type));
    AppendU32(out, static_cast<uint32_t>(payload.size()));
    out.append(payload.data(), payload.size());
    return out;
}

auto DecodeDaemonFrame(std::string_view bytes, DaemonFrame& out) -> bool
{
    if (bytes.size() < k_DaemonHeaderBytes)
    {
        return false;
    }
    if (std::memcmp(bytes.data(), k_DaemonMagic, sizeof(k_DaemonMagic)) != 0)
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
    if (ver != k_DaemonProtocolVersion || !ValidMsgType(typeRaw) || payloadLen > k_DaemonMaxFrameBytes ||
        bytes.size() != k_DaemonHeaderBytes + static_cast<size_t>(payloadLen))
    {
        return false;
    }
    out.m_Version = ver;
    out.m_Type = static_cast<DaemonMsgType>(typeRaw);
    out.m_Payload.assign(bytes.data() + k_DaemonHeaderBytes, payloadLen);
    return true;
}

auto EncodeStatusResp(const DaemonStatus& status) -> std::optional<std::string>
{
    constexpr size_t k_FixedOverhead = (5 * 8) + 8 + (11 * 8) + (6 * 4);
    size_t totalBytes = k_FixedOverhead;
    auto const k_AddLen = [&](size_t len) -> bool
    {
        if (len > k_DaemonMaxFrameBytes || totalBytes > k_DaemonMaxFrameBytes - len)
        {
            return false;
        }
        totalBytes += len;
        return true;
    };
    if (!k_AddLen(status.m_BuildId.size()) || !k_AddLen(status.m_Endpoint.size()) ||
        !k_AddLen(status.m_BudgetProfile.size()) || !k_AddLen(status.m_BudgetSource.size()) ||
        !k_AddLen(status.m_BudgetMode.size()) || !k_AddLen(status.m_BudgetDetailJson.size()))
    {
        return std::nullopt;
    }
    std::string out;
    out.reserve(totalBytes);
    AppendU64(out, status.m_Pid);
    AppendU64(out, status.m_UptimeSecs);
    AppendU64(out, status.m_RequestsServed);
    AppendU64(out, status.m_RssMib);
    AppendU64(out, status.m_CacheEntries);
    if (!AppendStr(out, status.m_BuildId, k_DaemonMaxFrameBytes) ||
        !AppendStr(out, status.m_Endpoint, k_DaemonMaxFrameBytes))
    {
        return std::nullopt;
    }
    if (out.size() + 8 > k_DaemonMaxFrameBytes)
    {
        return std::nullopt;
    }
    AppendU64(out, status.m_DaemonSnapshotMemHit);
    if (!AppendStr(out, status.m_BudgetProfile, k_DaemonMaxFrameBytes) ||
        !AppendStr(out, status.m_BudgetSource, k_DaemonMaxFrameBytes) ||
        !AppendStr(out, status.m_BudgetMode, k_DaemonMaxFrameBytes))
    {
        return std::nullopt;
    }
    if (out.size() + (size_t{11} * size_t{8}) > k_DaemonMaxFrameBytes)
    {
        return std::nullopt;
    }
    AppendU64(out, status.m_BudgetCombinedBytes);
    AppendU64(out, status.m_BudgetWorkerBytes);
    AppendU64(out, status.m_RetainedBytes);
    AppendU64(out, status.m_PinnedBytes);
    AppendU64(out, status.m_PinnedCount);
    AppendU64(out, status.m_PeakTransientBytes);
    AppendU64(out, status.m_Trims);
    AppendU64(out, status.m_Evictions);
    AppendU64(out, status.m_AdmitBlocked);
    AppendU64(out, status.m_StalePublishSuppressed);
    AppendU64(out, status.m_Cancellations);
    if (!AppendStr(out, status.m_BudgetDetailJson, k_DaemonMaxFrameBytes))
    {
        return std::nullopt;
    }
    return out;
}

auto DecodeStatusResp(std::string_view payload, DaemonStatus& out) -> bool
{
    if (payload.size() > k_DaemonMaxFrameBytes)
    {
        return false;
    }
    WireReader r(payload);
    DaemonStatus parsed;
    if (!r.ReadU64(parsed.m_Pid) || !r.ReadU64(parsed.m_UptimeSecs) || !r.ReadU64(parsed.m_RequestsServed) ||
        !r.ReadU64(parsed.m_RssMib) || !r.ReadU64(parsed.m_CacheEntries) || !r.ReadStr(parsed.m_BuildId) ||
        !r.ReadStr(parsed.m_Endpoint))
    {
        return false;
    }
    if (!r.AtEnd())
    {
        if (!r.ReadU64(parsed.m_DaemonSnapshotMemHit))
        {
            return false;
        }
    }
    if (!r.AtEnd())
    {
        if (!r.ReadStr(parsed.m_BudgetProfile) || !r.ReadStr(parsed.m_BudgetSource) ||
            !r.ReadStr(parsed.m_BudgetMode) || !r.ReadU64(parsed.m_BudgetCombinedBytes) ||
            !r.ReadU64(parsed.m_BudgetWorkerBytes) || !r.ReadU64(parsed.m_RetainedBytes) ||
            !r.ReadU64(parsed.m_PinnedBytes) || !r.ReadU64(parsed.m_PinnedCount) ||
            !r.ReadU64(parsed.m_PeakTransientBytes) || !r.ReadU64(parsed.m_Trims) || !r.ReadU64(parsed.m_Evictions) ||
            !r.ReadU64(parsed.m_AdmitBlocked) || !r.ReadU64(parsed.m_StalePublishSuppressed) ||
            !r.ReadU64(parsed.m_Cancellations) || !r.ReadStr(parsed.m_BudgetDetailJson) || !r.AtEnd())
        {
            return false;
        }
    }
    out = std::move(parsed);
    return true;
}

auto EncodeStopResp(bool ok) -> std::optional<std::string>
{
    std::string out;
    AppendU8(out, ok ? 1 : 0);
    return out;
}

auto DecodeStopResp(std::string_view payload, bool& okOut) -> bool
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

auto EncodeCompileReq(const DaemonCompileReq& req) -> std::optional<std::string>
{
    if (!ValidCompilerId(req.m_BuildId) || req.m_Argv.size() > k_DaemonMaxArgvCount ||
        req.m_Env.size() > k_DaemonMaxEnvCount)
    {
        return std::nullopt;
    }
    std::string out = req.m_BuildId;
    if (!AppendStr(out, req.m_Cwd, k_DaemonMaxFrameBytes))
    {
        return std::nullopt;
    }
    if (out.size() + 4 > k_DaemonMaxFrameBytes)
    {
        return std::nullopt;
    }
    AppendU32(out, static_cast<uint32_t>(req.m_Argv.size()));
    for (const auto& arg : req.m_Argv)
    {
        if (!AppendStr(out, arg, k_DaemonMaxFrameBytes))
        {
            return std::nullopt;
        }
    }
    if (out.size() + 4 > k_DaemonMaxFrameBytes)
    {
        return std::nullopt;
    }
    AppendU32(out, static_cast<uint32_t>(req.m_Env.size()));
    for (const auto& [k_K, k_V] : req.m_Env)
    {
        if (!AppendStr(out, k_K, k_DaemonMaxFrameBytes) || !AppendStr(out, k_V, k_DaemonMaxFrameBytes))
        {
            return std::nullopt;
        }
    }
    if (out.size() + 3 > k_DaemonMaxFrameBytes)
    {
        return std::nullopt;
    }
    AppendU8(out, req.m_StdinTty ? 1 : 0);
    AppendU8(out, req.m_StdoutTty ? 1 : 0);
    AppendU8(out, req.m_StderrTty ? 1 : 0);
    return out;
}

auto DecodeCompileReq(std::string_view payload, DaemonCompileReq& out) -> bool
{
    const auto k_Id = payload.substr(0, k_CompilerIdSize);
    if (payload.size() > k_DaemonMaxFrameBytes || !ValidCompilerId(k_Id))
    {
        return false;
    }
    WireReader r(payload.substr(k_CompilerIdSize));
    DaemonCompileReq parsed;
    parsed.m_BuildId = k_Id;
    if (!r.ReadStr(parsed.m_Cwd))
    {
        return false;
    }
    uint32_t argc = 0;
    if (!r.ReadU32(argc) || argc > k_DaemonMaxArgvCount || argc > r.Remaining() / 4)
    {
        return false;
    }
    parsed.m_Argv.reserve(argc);
    for (uint32_t i = 0; i < argc; ++i)
    {
        std::string arg;
        if (!r.ReadStr(arg))
        {
            return false;
        }
        parsed.m_Argv.push_back(std::move(arg));
    }
    uint32_t envc = 0;
    if (!r.ReadU32(envc) || envc > k_DaemonMaxEnvCount || envc > r.Remaining() / 8)
    {
        return false;
    }
    parsed.m_Env.reserve(envc);
    for (uint32_t i = 0; i < envc; ++i)
    {
        std::string k;
        std::string v;
        if (!r.ReadStr(k) || !r.ReadStr(v))
        {
            return false;
        }
        parsed.m_Env.emplace_back(std::move(k), std::move(v));
    }
    if (!r.ReadBool(parsed.m_StdinTty) || !r.ReadBool(parsed.m_StdoutTty) || !r.ReadBool(parsed.m_StderrTty) ||
        !r.AtEnd())
    {
        return false;
    }
    out = std::move(parsed);
    return true;
}

auto EncodeCompileResp(const DaemonCompileResp& resp) -> std::optional<std::string>
{
    std::string out;
    const size_t k_Approx = 4 + 4 + resp.m_StdoutBytes.size() + 4 + resp.m_StderrBytes.size() + 1 + 24;
    if (k_Approx > k_DaemonMaxFrameBytes)
    {
        return std::nullopt;
    }
    out.reserve(k_Approx);
    AppendI32(out, resp.m_ExitCode);
    if (!AppendStr(out, resp.m_StdoutBytes, k_DaemonMaxFrameBytes) ||
        !AppendStr(out, resp.m_StderrBytes, k_DaemonMaxFrameBytes))
    {
        return std::nullopt;
    }
    if (out.size() + 25 > k_DaemonMaxFrameBytes)
    {
        return std::nullopt;
    }
    AppendU8(out, resp.m_DaemonHit ? 1 : 0);
    AppendU64(out, resp.m_RssMib);
    AppendU64(out, resp.m_RequestsServed);
    AppendU64(out, resp.m_CacheEntries);
    return out;
}

auto DecodeCompileResp(std::string_view payload, DaemonCompileResp& out) -> bool
{
    if (payload.size() > k_DaemonMaxFrameBytes)
    {
        return false;
    }
    WireReader r(payload);
    DaemonCompileResp parsed;
    if (!r.ReadI32(parsed.m_ExitCode) || !r.ReadStr(parsed.m_StdoutBytes) || !r.ReadStr(parsed.m_StderrBytes) ||
        !r.ReadBool(parsed.m_DaemonHit) || !r.ReadU64(parsed.m_RssMib) || !r.ReadU64(parsed.m_RequestsServed) ||
        !r.ReadU64(parsed.m_CacheEntries) || !r.AtEnd())
    {
        return false;
    }
    out = std::move(parsed);
    return true;
}

} // namespace Agni
