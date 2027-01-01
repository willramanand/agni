#pragma once

// Phase 4A: Resident Compiler Daemon (`agni --daemon-serve` + transparent client path).
//
// Transport & Security (strictly local, current-user only):
//   - Windows: Named Pipe `\\.\pipe\agni-daemon-<endpoint_key>` created with
//     `PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS` and an
//     explicit owner-only DACL granting access strictly to the current user's SID (NEVER NULL).
//   - POSIX: Unix Domain Socket at `$XDG_RUNTIME_DIR/agni/daemon-<endpoint_key>.sock` (or
//     `$HOME/.cache/agni/daemon-<endpoint_key>.sock`), parent dir `0700`, socket `0600`, peer UID
//     verified via `SO_PEERCRED` / `getpeereid` before reading requests.
//   - Never placed in `%TEMP%` / `$TMPDIR`.
//   - The default endpoint key includes the build ID. An explicit AGNI_DAEMON_SOCKET
//     bypasses that key, so each compile also carries the expected build ID.

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Agni
{

inline constexpr char k_DaemonMagic[8] = {'A', 'G', 'N', 'D', '0', '1', '\0', '\0'};
inline constexpr uint32_t k_DaemonProtocolVersion = 2;
inline constexpr uint32_t k_DaemonHeaderBytes = 20;
inline constexpr uint32_t k_DaemonMaxFrameBytes = 4U * 1024U * 1024U; // 4 MiB
inline constexpr uint32_t k_DaemonMaxArgvCount = 4096;
inline constexpr uint32_t k_DaemonMaxEnvCount = 4096;
inline constexpr uint64_t k_DaemonDefaultIdleSecs = 300;
inline constexpr uint64_t k_DaemonPoolWorkerIdleSecs = 120;
inline constexpr uint64_t k_DaemonDefaultMaxRssMib = 1024;
inline constexpr uint32_t k_DaemonMaxPoolWorkers = 4; // slot 0 = primary, slots 1..3 = pool-1..3
inline constexpr uint32_t k_DaemonConnectTimeoutMs = 150;
inline constexpr uint32_t k_DaemonCompileConnectTimeoutMs = 500;
inline constexpr uint32_t k_DaemonSpawnWaitMs = 2000;

enum class DaemonMsgType : uint32_t
{
    StatusReq = 1,
    StatusResp = 2,
    StopReq = 3,
    StopResp = 4,
    CompileReq = 5,
    CompileResp = 6,
};

struct DaemonFrame
{
    uint32_t m_Version = k_DaemonProtocolVersion;
    DaemonMsgType m_Type = DaemonMsgType::StatusReq;
    std::string m_Payload;
};

struct DaemonStatus
{
    uint64_t m_Pid = 0;
    uint64_t m_UptimeSecs = 0;
    uint64_t m_RequestsServed = 0;
    uint64_t m_RssMib = 0;
    uint64_t m_CacheEntries = 0;
    uint64_t m_DaemonSnapshotMemHit = 0;
    std::string m_BuildId;
    std::string m_Endpoint;
    std::string m_BudgetProfile;
    std::string m_BudgetSource;
    std::string m_BudgetMode;
    uint64_t m_BudgetCombinedBytes = 0;
    uint64_t m_BudgetWorkerBytes = 0;
    uint64_t m_RetainedBytes = 0;
    uint64_t m_PinnedBytes = 0;
    uint64_t m_PinnedCount = 0;
    uint64_t m_PeakTransientBytes = 0;
    uint64_t m_Trims = 0;
    uint64_t m_Evictions = 0;
    uint64_t m_AdmitBlocked = 0;
    uint64_t m_StalePublishSuppressed = 0;
    uint64_t m_Cancellations = 0;
    std::string m_BudgetDetailJson;
};

struct DaemonWorkerStatus
{
    uint32_t m_Slot = 0;
    DaemonStatus m_Status;
};

struct DaemonCompileReq
{
    std::string m_BuildId; // fixed-width lowercase SHA-256, set by daemon_try_compile
    std::string m_Cwd;
    std::vector<std::string> m_Argv;
    std::vector<std::pair<std::string, std::string>> m_Env;
    bool m_StdinTty = false;
    bool m_StdoutTty = false;
    bool m_StderrTty = false;
};

struct DaemonCompileResp
{
    int32_t m_ExitCode = 1;
    std::string m_StdoutBytes;
    std::string m_StderrBytes;
    bool m_DaemonHit = false;
    uint64_t m_RssMib = 0;
    uint64_t m_RequestsServed = 0;
    uint64_t m_CacheEntries = 0;
};

// Pure wire protocol encoding/decoding (strictly bounded; every count validated against remaining
// bytes before `.reserve(...)`).
auto EncodeDaemonFrame(DaemonMsgType type, std::string_view payload) -> std::optional<std::string>;
auto DecodeDaemonFrame(std::string_view bytes, DaemonFrame& out) -> bool;

auto EncodeStatusResp(const DaemonStatus& status) -> std::optional<std::string>;
auto DecodeStatusResp(std::string_view payload, DaemonStatus& out) -> bool;

auto EncodeStopResp(bool ok) -> std::optional<std::string>;
auto DecodeStopResp(std::string_view payload, bool& okOut) -> bool;

auto EncodeCompileReq(const DaemonCompileReq& req) -> std::optional<std::string>;
auto DecodeCompileReq(std::string_view payload, DaemonCompileReq& out) -> bool;

auto EncodeCompileResp(const DaemonCompileResp& resp) -> std::optional<std::string>;
auto DecodeCompileResp(std::string_view payload, DaemonCompileResp& out) -> bool;

// Endpoint identity & address helpers (`pool_slot == 0` is the primary default daemon;
// `pool_slot == 1..daemon_max_pool_workers-1` are keyed pool workers `pool-1..pool-3`).
auto DaemonEndpointKeyForIdentity(std::string_view buildId, const std::filesystem::path& compilerExe,
                                  std::string_view userIdentity, uint32_t integrityRid, bool elevated,
                                  uint32_t poolSlot = 0) -> std::string;
auto DaemonEndpointKey(std::string_view buildId, const std::filesystem::path& compilerExe, uint32_t poolSlot = 0)
    -> std::string;
auto DaemonEndpointAddress(std::string_view buildId, const std::filesystem::path& compilerExe, uint32_t poolSlot = 0)
    -> std::string;

// Policy & environment helpers.
// Returns `true` for 1/on/auto/true, `false` for 0/off/false, `nullopt` if unset/unrecognized.
auto DaemonEnvEnabled() -> std::optional<bool>;
auto ResolveDaemonIdleSecs(std::optional<uint64_t> flagOverride = std::nullopt) -> uint64_t;
auto ResolveDaemonMaxRssMib(std::optional<uint64_t> flagOverride = std::nullopt) -> uint64_t;
auto ResolveDaemonMaxWorkers() -> uint32_t;

// Returns true when this invocation must bypass the daemon and execute directly in-process.
auto DaemonShouldBypass(int argc, const char* const* argv) -> bool;
auto DaemonShouldBypass(const std::vector<std::string>& argv) -> bool;

// Builds a `DaemonCompileReq` for the current client process, stripping `--daemon`.
auto BuildDaemonCompileReq(int argc, const char* const* argv) -> DaemonCompileReq;
// Builds a `DaemonCompileReq` from an explicit argv vector plus environment overrides (e.g. from
// the project driver calling the daemon directly).
auto BuildDaemonCompileReq(const std::vector<std::string>& argv,
                           const std::vector<std::pair<std::string, std::string>>& envOverrides, bool captureStdio)
    -> DaemonCompileReq;

// Returns true if an environment variable name is forwarded/managed across daemon requests.
auto IsDaemonForwardedEnvKey(std::string_view key) -> bool;

// Closes inherited file descriptors >= 3 in a freshly forked POSIX grandchild before execv.
void DaemonCloseInheritedFds() noexcept;

// Captures the current process's forwarded environment variables.
auto CollectDaemonClientEnv() -> std::vector<std::pair<std::string, std::string>>;

enum class DaemonRssMetricKind
{
    Unavailable,
    Current,
    Peak,
};

struct DaemonRssSample
{
    uint64_t m_Mib = 0;
    DaemonRssMetricKind m_Kind = DaemonRssMetricKind::Unavailable;
};

// Returns current live process resident set size in MiB on supported platforms (Windows
// `WorkingSetSize`, Linux `/proc/self/statm`, macOS `MACH_TASK_BASIC_INFO.resident_size`), or 0 if
// current RSS is unavailable (never silently substitutes lifetime peak RSS).
auto DaemonCurrentRssMib() -> uint64_t;
// Samples current live RSS when available, otherwise falls back to lifetime peak RSS explicitly
// labeled `DaemonRssMetricKind::Peak` (or `Unavailable` when neither can be read).
auto DaemonSampleRss() -> DaemonRssSample;
auto DaemonRssMetricName(DaemonRssMetricKind kind) noexcept -> std::string_view;

// Global flag indicating we are inside `agni --daemon-serve` (disables `std::_Exit`, routes
// linker output capture cleanly through `std::cerr`).
auto DaemonIsServerProcess() noexcept -> bool;
void DaemonSetServerProcess(bool value) noexcept;

// Client operations (timeout-bounded; return false/nullopt on connect/IPC failure so callers can
// fall back cleanly to direct execution).
auto DaemonQueryStatus(std::string_view buildId, const std::filesystem::path& compilerExe, uint32_t poolSlot = 0)
    -> std::optional<DaemonStatus>;
auto DaemonQueryAllStatus(std::string_view buildId, const std::filesystem::path& compilerExe)
    -> std::vector<DaemonWorkerStatus>;
auto DaemonRequestStop(std::string_view buildId, const std::filesystem::path& compilerExe, uint32_t poolSlot = 0)
    -> bool;
auto DaemonRequestStopAll(std::string_view buildId, const std::filesystem::path& compilerExe) -> uint32_t;
auto DaemonSpawnServerProcess(const std::filesystem::path& compilerExe, std::optional<uint64_t> idleSecs = std::nullopt,
                              std::optional<uint64_t> maxRssMib = std::nullopt, uint32_t poolSlot = 0,
                              std::optional<std::string_view> budgetProfile = std::nullopt,
                              std::optional<uint64_t> cacheBudgetBytes = std::nullopt) -> bool;
auto DaemonStartDetached(const std::filesystem::path& compilerExe, std::string_view buildId,
                         std::optional<uint64_t> idleSecs = std::nullopt,
                         std::optional<uint64_t> maxRssMib = std::nullopt, uint32_t poolSlot = 0,
                         std::optional<std::string_view> budgetProfile = std::nullopt,
                         std::optional<uint64_t> cacheBudgetBytes = std::nullopt) -> bool;
auto DaemonTryCompile(std::string_view buildId, const std::filesystem::path& compilerExe, DaemonCompileReq req,
                      DaemonCompileResp& resp, bool autoSpawn, uint32_t poolSlot = 0) -> bool;

// Formats status reports consistently across `agni daemon status` and `agni --daemon-status`.
auto FormatDaemonStatusJson(const std::vector<DaemonWorkerStatus>& workers, std::string_view buildId,
                            std::string_view primaryEndpoint) -> std::string;
auto FormatDaemonStatusHuman(const std::vector<DaemonWorkerStatus>& workers) -> std::string;

// Server entry point (`agni --daemon-serve`).
struct DaemonServeOptions
{
    uint64_t m_IdleTimeoutSecs = k_DaemonDefaultIdleSecs;
    uint64_t m_MaxRssMib = k_DaemonDefaultMaxRssMib;
    uint32_t m_PoolSlot = 0;
    std::string m_BuildId;
    std::filesystem::path m_CompilerExe;
    std::optional<std::string> m_BudgetProfile;
    std::optional<uint64_t> m_CacheBudgetBytes;
};

using DaemonCompileHandler = std::function<DaemonCompileResp(const DaemonCompileReq&)>;
using DaemonEvictCallback = std::function<void()>;
using DaemonCacheCountCallback = std::function<uint64_t()>;

auto DaemonServe(const DaemonServeOptions& options, const DaemonCompileHandler& handler,
                 const DaemonEvictCallback& onEvict, const DaemonCacheCountCallback& cacheCount) -> int;

} // namespace Agni
