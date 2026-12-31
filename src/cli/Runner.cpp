#include "cli/Runner.hpp"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "cli/TargetDoctor.hpp"
#include "platform/Environment.hpp"
#include "platform/Subprocess.hpp"
#include "support/json_escape/JsonEscape.hpp"

namespace Agni::Cli
{
namespace
{
namespace Fs = std::filesystem;

#ifdef __linux__
constexpr char k_PathListSep = ':';

auto FindExecutableOnPath(std::string_view name) -> std::string
{
    const auto k_PathEnv = TryEnvironmentValue("PATH");
    if (!k_PathEnv || !*k_PathEnv || (*k_PathEnv)->empty())
    {
        return {};
    }
    const std::string_view k_PathList(**k_PathEnv);
    std::size_t pos = 0;
    while (pos <= k_PathList.size())
    {
        const std::size_t k_Next = k_PathList.find(k_PathListSep, pos);
        const std::string_view k_Dir =
            k_Next == std::string_view::npos ? k_PathList.substr(pos) : k_PathList.substr(pos, k_Next - pos);
        if (!k_Dir.empty())
        {
            std::error_code ec;
            const Fs::path k_Candidate = Fs::path(k_Dir) / std::string(name);
            if (Fs::is_regular_file(k_Candidate, ec) && !ec)
            {
                return k_Candidate.string();
            }
        }
        if (k_Next == std::string_view::npos)
        {
            break;
        }
        pos = k_Next + 1;
    }
    return {};
}
#endif

auto ContainsLoaderError(std::string_view stderrText) -> bool
{
    static constexpr std::string_view k_Markers[] = {
        "Could not open '/lib/ld-linux",
        "error while loading shared libraries",
        "cannot open shared object file",
        "Exec format error",
        "Invalid ELF image",
        "Unsupported auxv",
    };
    for (const auto k_Marker : k_Markers)
    {
        if (stderrText.find(k_Marker) != std::string_view::npos)
        {
            return true;
        }
    }
    return false;
}

auto ContainsAbsoluteHostPath(std::string_view arg) -> bool
{
    if (arg.starts_with('/') || arg.starts_with('\\'))
    {
        return true;
    }
    if (arg.size() >= 2 && std::isalpha(static_cast<unsigned char>(arg[0])) && arg[1] == ':')
    {
        return true;
    }
    return false;
}
} // namespace

auto RunOutcomeName(RunOutcomeKind kind) noexcept -> std::string_view
{
    switch (kind)
    {
    case RunOutcomeKind::Exited:
        return "exited";
    case RunOutcomeKind::Panic:
        return "panic";
    case RunOutcomeKind::MissingRunner:
        return "runner_missing";
    case RunOutcomeKind::LoaderError:
        return "loader_error";
    case RunOutcomeKind::Signal:
        return "signal";
    case RunOutcomeKind::Timeout:
        return "timeout";
    case RunOutcomeKind::Cancelled:
        return "cancelled";
    }
    return "exited";
}

auto ResolveExecutionPlan(const TargetDescription& target, std::string_view explicitRunner, const Fs::path& sysrootPath)
    -> ExecutionPlan
{
    ExecutionPlan plan;
    if (explicitRunner.empty())
    {
        if (Agni::IsHostTarget(target))
        {
            plan.m_Mode = ExecutionMode::Direct;
            return plan;
        }
        plan.m_Mode = ExecutionMode::None;
        plan.m_Reason = std::string(k_ReasonUnsupportedMode);
        plan.m_Remedy = "foreign target '" + std::string(target.m_Name) +
                        "' cannot execute directly; pass --runner qemu-user on a Linux host or use agni test --no-run "
                        "--format json for remote execution";
        return plan;
    }
    if (explicitRunner != "qemu-user")
    {
        plan.m_Mode = ExecutionMode::None;
        plan.m_Reason = std::string(k_ReasonUnsupportedMode);
        plan.m_Remedy = "unsupported --runner value '" + std::string(explicitRunner) + "'; expected 'qemu-user'";
        return plan;
    }
    plan.m_Runner = "qemu-user";
#ifdef __linux__
    if (std::string_view(target.m_Os) != "linux" || std::string_view(target.m_Arch) != "aarch64")
    {
        plan.m_Mode = ExecutionMode::None;
        plan.m_Reason = std::string(k_ReasonUnsupportedMode);
        plan.m_Remedy = "qemu-user runner supports linux-arm64 targets only, got '" + std::string(target.m_Name) + "'";
        return plan;
    }
    if (sysrootPath.empty())
    {
        plan.m_Mode = ExecutionMode::None;
        plan.m_Reason = std::string(k_ReasonSdkMissing);
        plan.m_Remedy = "qemu-user requires a target SDK sysroot (-L <sysroot>); pass --target-sdk PATH";
        return plan;
    }
    std::error_code ec;
    if (!Fs::is_directory(sysrootPath, ec) || ec)
    {
        plan.m_Mode = ExecutionMode::None;
        plan.m_Reason = std::string(k_ReasonSysrootIncomplete);
        plan.m_Remedy = "qemu-user sysroot directory does not exist: " + sysrootPath.string();
        return plan;
    }
    const std::string k_Qemu = FindExecutableOnPath("qemu-aarch64");
    if (k_Qemu.empty())
    {
        plan.m_Mode = ExecutionMode::None;
        plan.m_Reason = std::string(k_ReasonRunnerMissing);
        plan.m_Remedy = "qemu-aarch64 was not found on PATH; install qemu-user or use agni test --no-run --format json";
        return plan;
    }
    plan.m_Mode = ExecutionMode::QemuUser;
    plan.m_RunnerPath = k_Qemu;
    plan.m_Sysroot = sysrootPath;
    return plan;
#else
    (void)sysrootPath;
    plan.m_Mode = ExecutionMode::None;
    plan.m_Reason = std::string(k_ReasonUnsupportedMode);
    plan.m_Remedy =
        "qemu-user runner is supported on Linux hosts only; on Windows build with --target-sdk and run agni test "
        "--no-run --format json, then execute the bundle on Linux ARM64";
    return plan;
#endif
}

auto BuildRunnerArgv(const ExecutionPlan& plan, const Fs::path& executable, const std::vector<std::string>& args)
    -> std::vector<std::string>
{
    std::vector<std::string> argv;
    if (plan.m_Mode == ExecutionMode::QemuUser)
    {
        argv.reserve(4 + args.size());
        argv.push_back(plan.m_RunnerPath);
        argv.emplace_back("-L");
        argv.push_back(plan.m_Sysroot.string());
        argv.push_back(executable.string());
    }
    else
    {
        argv.reserve(1 + args.size());
        argv.push_back(executable.string());
    }
    argv.insert(argv.end(), args.begin(), args.end());
    return argv;
}

auto ClassifyRunOutcome(bool spawned, int exitCode, const std::string& stderrText, const std::string& spawnError,
                        bool wasCancelled, bool usedQemu) -> RunResult
{
    RunResult result;
    result.m_ExitCode = exitCode;
    result.m_Err = stderrText;
    if (wasCancelled)
    {
        result.m_Kind = RunOutcomeKind::Cancelled;
        result.m_ExitCode = 130;
        result.m_Detail = "execution cancelled";
        return result;
    }
    if (!spawned)
    {
        if (spawnError.find("timed out") != std::string::npos)
        {
            result.m_Kind = RunOutcomeKind::Timeout;
            result.m_Detail = spawnError;
            return result;
        }
        result.m_Kind = usedQemu ? RunOutcomeKind::MissingRunner : RunOutcomeKind::LoaderError;
        result.m_Detail = spawnError;
        return result;
    }
#ifndef _WIN32
    if (exitCode < 0)
    {
        result.m_Kind = RunOutcomeKind::Signal;
        result.m_Signal = -exitCode;
        result.m_Detail = "terminated by signal " + std::to_string(result.m_Signal);
        return result;
    }
    if (exitCode > 128 && exitCode < 192)
    {
        result.m_Kind = RunOutcomeKind::Signal;
        result.m_Signal = exitCode - 128;
        result.m_Detail = "terminated by signal " + std::to_string(result.m_Signal);
        return result;
    }
#endif
    if (usedQemu && exitCode == 127 && !ContainsLoaderError(stderrText))
    {
        result.m_Kind = RunOutcomeKind::MissingRunner;
        result.m_Detail = "qemu-user runner not found or not executable";
        return result;
    }
    if (exitCode == 127 || ContainsLoaderError(stderrText))
    {
        result.m_Kind = RunOutcomeKind::LoaderError;
        result.m_Detail = "dynamic loader or executable format error";
        return result;
    }
    if (exitCode == 3)
    {
        result.m_Kind = RunOutcomeKind::Panic;
        result.m_Detail = "process panicked (exit 3)";
        return result;
    }
    result.m_Kind = RunOutcomeKind::Exited;
    return result;
}

auto ExecuteWithPlan(const ExecutionPlan& plan, const Fs::path& executable, const std::vector<std::string>& args,
                     unsigned timeoutMs, std::size_t outputLimit, const std::atomic<bool>* cancelled) -> RunResult
{
    if (!plan.Runnable())
    {
        RunResult res;
        res.m_Kind =
            plan.m_Reason == k_ReasonRunnerMissing ? RunOutcomeKind::MissingRunner : RunOutcomeKind::LoaderError;
        res.m_ExitCode = 1;
        res.m_Detail = plan.m_Remedy.empty() ? plan.m_Reason : plan.m_Remedy;
        res.m_Err = res.m_Detail;
        return res;
    }
    if (cancelled && cancelled->load())
    {
        return ClassifyRunOutcome(false, 130, {}, {}, true, plan.m_Mode == ExecutionMode::QemuUser);
    }
    const auto k_Argv = BuildRunnerArgv(plan, executable, args);
    const bool k_UsedQemu = plan.m_Mode == ExecutionMode::QemuUser;
    auto out =
        TryCaptureProcess(k_Argv, outputLimit, false, timeoutMs, nullptr, nullptr, nullptr, nullptr, false, true);
    if (!out)
    {
        const bool k_CancelledNow = cancelled && cancelled->load();
        return ClassifyRunOutcome(false, 1, {}, out.error(), k_CancelledNow, k_UsedQemu);
    }
    const bool k_CancelledNow = cancelled && cancelled->load();
    RunResult classified = ClassifyRunOutcome(true, out->m_ExitCode, out->m_Err, {}, k_CancelledNow, k_UsedQemu);
    classified.m_Out = std::move(out->m_Out);
    classified.m_Truncated = out->m_Truncated;
    return classified;
}

auto IsSafeRelativeBundlePath(std::string_view path) -> bool
{
    if (path.empty() || path == ".")
    {
        return false;
    }
    if (ContainsAbsoluteHostPath(path) || path.find('\\') != std::string_view::npos)
    {
        return false;
    }
    std::size_t pos = 0;
    while (pos <= path.size())
    {
        const std::size_t k_Next = path.find('/', pos);
        const std::string_view k_Seg =
            k_Next == std::string_view::npos ? path.substr(pos) : path.substr(pos, k_Next - pos);
        if (k_Seg.empty() || k_Seg == "." || k_Seg == "..")
        {
            return false;
        }
        if (k_Next == std::string_view::npos)
        {
            break;
        }
        pos = k_Next + 1;
    }
    return true;
}

auto MakeRelativeBundlePath(const Fs::path& base, const Fs::path& target) -> std::expected<std::string, std::string>
{
    std::error_code ec;
    const Fs::path k_Rel = Fs::relative(target, base, ec);
    if (ec || k_Rel.empty())
    {
        return std::unexpected("cannot compute relative bundle path for " + target.string());
    }
    std::string posix = k_Rel.generic_string();
    if (!IsSafeRelativeBundlePath(posix))
    {
        return std::unexpected("bundle path escapes root or is absolute: " + posix);
    }
    return posix;
}

auto EmitTestManifestJson(const TestTransportManifest& manifest) -> std::expected<std::string, std::string>
{
    if (manifest.m_Schema != 1)
    {
        return std::unexpected("unsupported test transport manifest schema");
    }
    std::string out =
        "{\"schema\":1,\"format\":\"agni-test-bundle/1\",\"target\":" + Agni::Support::JsonString(manifest.m_Target) +
        ",\"triple\":" + Agni::Support::JsonString(manifest.m_Triple) +
        ",\"build_id\":" + Agni::Support::JsonString(manifest.m_BuildId) +
        ",\"runtime_id\":" + Agni::Support::JsonString(manifest.m_RuntimeId) +
        ",\"metadata\":{\"profile\":" + Agni::Support::JsonString(manifest.m_Profile) + "},\"tests\":[";
    for (std::size_t i = 0; i < manifest.m_Tests.size(); ++i)
    {
        const auto& t = manifest.m_Tests[i];
        if (!IsSafeRelativeBundlePath(t.m_Executable))
        {
            return std::unexpected("non-relative or unsafe executable path in test manifest: " + t.m_Executable);
        }
        if (t.m_Cwd != "." && !IsSafeRelativeBundlePath(t.m_Cwd))
        {
            return std::unexpected("non-relative or unsafe cwd in test manifest: " + t.m_Cwd);
        }
        if (t.m_Sha256.size() != 64)
        {
            return std::unexpected("invalid SHA256 digest in test manifest for " + t.m_Id);
        }
        for (const auto& arg : t.m_Argv)
        {
            if (ContainsAbsoluteHostPath(arg))
            {
                return std::unexpected("absolute host path forbidden in test manifest argv: " + arg);
            }
        }
        if (i > 0)
        {
            out += ',';
        }
        const std::size_t k_ArgStart =
            (!t.m_Argv.empty() && t.m_Argv.front() == t.m_Executable) ? std::size_t{1} : std::size_t{0};
        const double k_TimeoutSec = t.m_TimeoutMs > 0 ? static_cast<double>(t.m_TimeoutMs) / 1000.0 : 30.0;
        out += "{\"id\":" + Agni::Support::JsonString(t.m_Id) +
               ",\"executable\":" + Agni::Support::JsonString(t.m_Executable) +
               ",\"sha256\":" + Agni::Support::JsonString(t.m_Sha256) +
               ",\"mode\":" + Agni::Support::JsonString(t.m_Mode) + ",\"cwd\":" + Agni::Support::JsonString(t.m_Cwd) +
               ",\"args\":[";
        for (std::size_t j = k_ArgStart; j < t.m_Argv.size(); ++j)
        {
            if (j > k_ArgStart)
            {
                out += ',';
            }
            out += Agni::Support::JsonString(t.m_Argv[j]);
        }
        out += "],\"timeout_sec\":" + std::to_string(k_TimeoutSec) + ",\"data\":[";
        for (std::size_t j = 0; j < t.m_Data.size(); ++j)
        {
            const auto& d = t.m_Data[j];
            if (!IsSafeRelativeBundlePath(d.m_Path))
            {
                return std::unexpected("non-relative or unsafe data path in test manifest: " + d.m_Path);
            }
            if (j > 0)
            {
                out += ',';
            }
            out += "{\"path\":" + Agni::Support::JsonString(d.m_Path) +
                   ",\"sha256\":" + Agni::Support::JsonString(d.m_Sha256) +
                   ",\"mode\":" + Agni::Support::JsonString(d.m_Mode) + '}';
        }
        out += "]}";
    }
    out += "]}\n";
    return out;
}

} // namespace Agni::Cli
