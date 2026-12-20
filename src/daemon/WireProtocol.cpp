#include "daemon/WireProtocol.hpp"

#include "compiler_identity.hpp"

#include <cstring>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace crux {
namespace daemon_internal {

void append_u8(std::string& out, uint8_t v) {
    out.push_back(static_cast<char>(v));
}

void append_u32(std::string& out, uint32_t v) {
    const unsigned char buf[4] = {
        static_cast<unsigned char>(v & 0xFFU),
        static_cast<unsigned char>((v >> 8U) & 0xFFU),
        static_cast<unsigned char>((v >> 16U) & 0xFFU),
        static_cast<unsigned char>((v >> 24U) & 0xFFU),
    };
    out.append(reinterpret_cast<const char*>(buf), 4);
}

void append_i32(std::string& out, int32_t v) {
    append_u32(out, static_cast<uint32_t>(v));
}

void append_u64(std::string& out, uint64_t v) {
    for (unsigned shift = 0; shift < 64; shift += 8) {
        out.push_back(static_cast<char>((v >> shift) & 0xFFU));
    }
}

bool append_str(std::string& out, std::string_view s, size_t max_total) {
    if (s.size() > max_total || out.size() + 4 > max_total ||
        s.size() > max_total - out.size() - 4) {
        return false;
    }
    append_u32(out, static_cast<uint32_t>(s.size()));
    out.append(s.data(), s.size());
    return true;
}

bool valid_msg_type(uint32_t raw) {
    return raw >= static_cast<uint32_t>(DaemonMsgType::StatusReq) &&
           raw <= static_cast<uint32_t>(DaemonMsgType::CompileResp);
}

bool ascii_iequals(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) {
        return false;
    }
    for (size_t i = 0; i < a.size(); ++i) {
        const auto ca = static_cast<unsigned char>(a[i]);
        const auto cb = static_cast<unsigned char>(b[i]);
        const auto la = (ca >= 'A' && ca <= 'Z') ? static_cast<unsigned char>(ca - 'A' + 'a') : ca;
        const auto lb = (cb >= 'A' && cb <= 'Z') ? static_cast<unsigned char>(cb - 'A' + 'a') : cb;
        if (la != lb) {
            return false;
        }
    }
    return true;
}

bool ascii_istarts_with(std::string_view s, std::string_view prefix) {
    return s.size() >= prefix.size() && ascii_iequals(s.substr(0, prefix.size()), prefix);
}

} // namespace daemon_internal

// --- Wire protocol implementation ---

using daemon_internal::append_i32;
using daemon_internal::append_str;
using daemon_internal::append_u32;
using daemon_internal::append_u64;
using daemon_internal::append_u8;
using daemon_internal::valid_msg_type;
using daemon_internal::WireReader;

std::optional<std::string> encode_daemon_frame(DaemonMsgType type, std::string_view payload) {
    if (payload.size() > daemon_max_frame_bytes) {
        return std::nullopt;
    }
    std::string out;
    out.reserve(daemon_header_bytes + payload.size());
    out.append(daemon_magic, sizeof(daemon_magic));
    append_u32(out, daemon_protocol_version);
    append_u32(out, static_cast<uint32_t>(type));
    append_u32(out, static_cast<uint32_t>(payload.size()));
    out.append(payload.data(), payload.size());
    return out;
}

bool decode_daemon_frame(std::string_view bytes, DaemonFrame& out) {
    if (bytes.size() < daemon_header_bytes) {
        return false;
    }
    if (std::memcmp(bytes.data(), daemon_magic, sizeof(daemon_magic)) != 0) {
        return false;
    }
    WireReader r(bytes.substr(8, 12));
    uint32_t ver = 0, type_raw = 0, payload_len = 0;
    if (!r.read_u32(ver) || !r.read_u32(type_raw) || !r.read_u32(payload_len)) {
        return false;
    }
    if (ver != daemon_protocol_version || !valid_msg_type(type_raw) ||
        payload_len > daemon_max_frame_bytes ||
        bytes.size() != daemon_header_bytes + static_cast<size_t>(payload_len)) {
        return false;
    }
    out.version = ver;
    out.type = static_cast<DaemonMsgType>(type_raw);
    out.payload.assign(bytes.data() + daemon_header_bytes, payload_len);
    return true;
}

std::optional<std::string> encode_status_resp(const DaemonStatus& status) {
    if (status.build_id.size() > daemon_max_frame_bytes ||
        status.endpoint.size() > daemon_max_frame_bytes ||
        56 + status.build_id.size() + status.endpoint.size() > daemon_max_frame_bytes) {
        return std::nullopt;
    }
    std::string out;
    out.reserve(56 + status.build_id.size() + status.endpoint.size());
    append_u64(out, status.pid);
    append_u64(out, status.uptime_secs);
    append_u64(out, status.requests_served);
    append_u64(out, status.rss_mib);
    append_u64(out, status.cache_entries);
    if (!append_str(out, status.build_id, daemon_max_frame_bytes) ||
        !append_str(out, status.endpoint, daemon_max_frame_bytes)) {
        return std::nullopt;
    }
    append_u64(out, status.daemon_snapshot_mem_hit);
    return out;
}

bool decode_status_resp(std::string_view payload, DaemonStatus& out) {
    if (payload.size() > daemon_max_frame_bytes) {
        return false;
    }
    WireReader r(payload);
    DaemonStatus parsed;
    if (!r.read_u64(parsed.pid) || !r.read_u64(parsed.uptime_secs) ||
        !r.read_u64(parsed.requests_served) || !r.read_u64(parsed.rss_mib) ||
        !r.read_u64(parsed.cache_entries) || !r.read_str(parsed.build_id) ||
        !r.read_str(parsed.endpoint)) {
        return false;
    }
    if (!r.at_end()) {
        if (!r.read_u64(parsed.daemon_snapshot_mem_hit) || !r.at_end()) {
            return false;
        }
    }
    out = std::move(parsed);
    return true;
}

std::optional<std::string> encode_stop_resp(bool ok) {
    std::string out;
    append_u8(out, ok ? 1 : 0);
    return out;
}

bool decode_stop_resp(std::string_view payload, bool& ok_out) {
    WireReader r(payload);
    bool ok = false;
    if (!r.read_bool(ok) || !r.at_end()) {
        return false;
    }
    ok_out = ok;
    return true;
}

std::optional<std::string> encode_compile_req(const DaemonCompileReq& req) {
    if (!valid_compiler_id(req.build_id) || req.argv.size() > daemon_max_argv_count ||
        req.env.size() > daemon_max_env_count) {
        return std::nullopt;
    }
    std::string out = req.build_id;
    if (!append_str(out, req.cwd, daemon_max_frame_bytes)) {
        return std::nullopt;
    }
    if (out.size() + 4 > daemon_max_frame_bytes) {
        return std::nullopt;
    }
    append_u32(out, static_cast<uint32_t>(req.argv.size()));
    for (const auto& arg : req.argv) {
        if (!append_str(out, arg, daemon_max_frame_bytes)) {
            return std::nullopt;
        }
    }
    if (out.size() + 4 > daemon_max_frame_bytes) {
        return std::nullopt;
    }
    append_u32(out, static_cast<uint32_t>(req.env.size()));
    for (const auto& [k, v] : req.env) {
        if (!append_str(out, k, daemon_max_frame_bytes) ||
            !append_str(out, v, daemon_max_frame_bytes)) {
            return std::nullopt;
        }
    }
    if (out.size() + 3 > daemon_max_frame_bytes) {
        return std::nullopt;
    }
    append_u8(out, req.stdin_tty ? 1 : 0);
    append_u8(out, req.stdout_tty ? 1 : 0);
    append_u8(out, req.stderr_tty ? 1 : 0);
    return out;
}

bool decode_compile_req(std::string_view payload, DaemonCompileReq& out) {
    const auto id = payload.substr(0, compiler_id_size);
    if (payload.size() > daemon_max_frame_bytes || !valid_compiler_id(id)) {
        return false;
    }
    WireReader r(payload.substr(compiler_id_size));
    DaemonCompileReq parsed;
    parsed.build_id = id;
    if (!r.read_str(parsed.cwd)) {
        return false;
    }
    uint32_t argc = 0;
    if (!r.read_u32(argc) || argc > daemon_max_argv_count || argc > r.remaining() / 4) {
        return false;
    }
    parsed.argv.reserve(argc);
    for (uint32_t i = 0; i < argc; ++i) {
        std::string arg;
        if (!r.read_str(arg)) {
            return false;
        }
        parsed.argv.push_back(std::move(arg));
    }
    uint32_t envc = 0;
    if (!r.read_u32(envc) || envc > daemon_max_env_count || envc > r.remaining() / 8) {
        return false;
    }
    parsed.env.reserve(envc);
    for (uint32_t i = 0; i < envc; ++i) {
        std::string k, v;
        if (!r.read_str(k) || !r.read_str(v)) {
            return false;
        }
        parsed.env.emplace_back(std::move(k), std::move(v));
    }
    if (!r.read_bool(parsed.stdin_tty) || !r.read_bool(parsed.stdout_tty) ||
        !r.read_bool(parsed.stderr_tty) || !r.at_end()) {
        return false;
    }
    out = std::move(parsed);
    return true;
}

std::optional<std::string> encode_compile_resp(const DaemonCompileResp& resp) {
    std::string out;
    const size_t approx = 4 + 4 + resp.stdout_bytes.size() + 4 + resp.stderr_bytes.size() + 1 + 24;
    if (approx > daemon_max_frame_bytes) {
        return std::nullopt;
    }
    out.reserve(approx);
    append_i32(out, resp.exit_code);
    if (!append_str(out, resp.stdout_bytes, daemon_max_frame_bytes) ||
        !append_str(out, resp.stderr_bytes, daemon_max_frame_bytes)) {
        return std::nullopt;
    }
    if (out.size() + 25 > daemon_max_frame_bytes) {
        return std::nullopt;
    }
    append_u8(out, resp.daemon_hit ? 1 : 0);
    append_u64(out, resp.rss_mib);
    append_u64(out, resp.requests_served);
    append_u64(out, resp.cache_entries);
    return out;
}

bool decode_compile_resp(std::string_view payload, DaemonCompileResp& out) {
    if (payload.size() > daemon_max_frame_bytes) {
        return false;
    }
    WireReader r(payload);
    DaemonCompileResp parsed;
    if (!r.read_i32(parsed.exit_code) || !r.read_str(parsed.stdout_bytes) ||
        !r.read_str(parsed.stderr_bytes) || !r.read_bool(parsed.daemon_hit) ||
        !r.read_u64(parsed.rss_mib) || !r.read_u64(parsed.requests_served) ||
        !r.read_u64(parsed.cache_entries) || !r.at_end()) {
        return false;
    }
    out = std::move(parsed);
    return true;
}

} // namespace crux
