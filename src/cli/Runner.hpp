#pragma once

#include <atomic>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#include "Target.hpp"

namespace Agni::Cli
{
enum class ExecutionMode
{
    Direct,
    QemuUser,
    None
};

// Aligned 1:1 with Wave 2 §3.3 ExecutionPlan.
struct ExecutionPlan
{
    ExecutionMode m_Mode = ExecutionMode::None;
    std::string m_Runner;
    std::string m_RunnerPath;
    std::filesystem::path m_Sysroot;
    std::string m_Reason;
    std::string m_Remedy;

    [[nodiscard]]
    auto Runnable() const noexcept -> bool
    {
        return m_Mode != ExecutionMode::None;
    }
};

enum class RunOutcomeKind
{
    Exited,
    Panic,
    MissingRunner,
    LoaderError,
    Signal,
    Timeout,
    Cancelled
};

[[nodiscard]]
auto RunOutcomeName(RunOutcomeKind kind) noexcept -> std::string_view;

struct RunResult
{
    RunOutcomeKind m_Kind = RunOutcomeKind::Exited;
    int m_ExitCode = 1;
    int m_Signal = 0;
    std::string m_Out;
    std::string m_Err;
    bool m_Truncated = false;
    std::string m_Detail;
};

// Resolves explicit execution plan. NEVER auto-detects or falls back to QEMU
// without explicit `--runner qemu-user`. Refuses `qemu-user` on non-Linux hosts.
[[nodiscard]]
auto ResolveExecutionPlan(const TargetDescription& target, std::string_view explicitRunner,
                          const std::filesystem::path& sysrootPath) -> ExecutionPlan;

// Builds fixed structured argv (never shell-evaluated):
// - Direct:   `<exe> [args...]`
// - QemuUser: `<qemu-aarch64> -L <sysroot> <exe> [args...]`
[[nodiscard]]
auto BuildRunnerArgv(const ExecutionPlan& plan, const std::filesystem::path& executable,
                     const std::vector<std::string>& args) -> std::vector<std::string>;

// Classifies a completed or failed child process run (missing runner, loader error,
// Agni panic exit 3, POSIX signal, timeout, cancellation).
[[nodiscard]]
auto ClassifyRunOutcome(bool spawned, int exitCode, const std::string& stderrText, const std::string& spawnError,
                        bool wasCancelled, bool usedQemu) -> RunResult;

// Executes an artifact using a validated ExecutionPlan without invoking any shell.
[[nodiscard]]
auto ExecuteWithPlan(const ExecutionPlan& plan, const std::filesystem::path& executable,
                     const std::vector<std::string>& args, unsigned timeoutMs, std::size_t outputLimit,
                     const std::atomic<bool>* cancelled = nullptr) -> RunResult;

struct TestBundleDataFile
{
    std::string m_Path;
    std::string m_Sha256;
    std::string m_Mode = "0644";
};

struct TestBundleArtifact
{
    std::string m_Id;
    std::string m_Kind; // "unit" or "program"
    std::string m_Executable;
    std::string m_Sha256;
    std::string m_Mode = "0755";
    std::string m_Cwd = ".";
    std::vector<std::string> m_Argv;
    std::uint32_t m_TimeoutMs = 120000;
    std::vector<TestBundleDataFile> m_Data;
};

struct TestTransportManifest
{
    int m_Schema = 1;
    std::string m_Target;
    std::string m_Triple;
    std::string m_Profile;
    std::string m_BuildId;
    std::string m_RuntimeId;
    std::vector<TestBundleArtifact> m_Tests;
};

// Rejects empty paths, absolute host paths (POSIX or Windows drive/UNC), backslashes,
// and `..` traversal components.
[[nodiscard]]
auto IsSafeRelativeBundlePath(std::string_view path) -> bool;

// Normalizes a relative filesystem path to portable `/` spelling and rejects unsafe paths.
[[nodiscard]]
auto MakeRelativeBundlePath(const std::filesystem::path& base, const std::filesystem::path& target)
    -> std::expected<std::string, std::string>;

// Serializes test transport manifest v1 JSON. Fails if any executable, data path,
// cwd, or argv entry contains an absolute host path or traversal.
[[nodiscard]]
auto EmitTestManifestJson(const TestTransportManifest& manifest) -> std::expected<std::string, std::string>;

} // namespace Agni::Cli
