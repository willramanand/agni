#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace Agni
{

auto NativeProcessId() -> uint64_t;
#ifdef _WIN32
// Whether linker affinity can enforce a budget without changing PDB options.
auto SingleProcessorGroup() -> bool;
#endif

enum class ProcessPriority
{
    BelowNormal,
    Normal,
    High
};

auto ValidProcessPriority(std::string_view value) -> bool;
auto ParseProcessPriority(std::string_view value) -> std::optional<ProcessPriority>;
auto ProcessPriorityName(ProcessPriority priority) -> std::string_view;

// Use the explicit CLI priority, then AGNI_PRIORITY. Without a valid setting,
// default to kBelowNormal when hardware concurrency exceeds two and kNormal
// otherwise.
auto ResolveProcessPriority(std::string_view flagValue) -> ProcessPriority;

// Process-wide runtime settings for Agni, applied at startup
// (P2 a5, history.md#fast-builds-p2 Notes `### a5`). glibc: a 64 MiB malloc top
// pad (D-P2.33).
void TuneProcess();

// Applies the resolved OS priority / EcoQoS policy to this process. Called
// after CLI options are parsed so --priority=normal|high is never preempted by
// an irreversible nice() raise on Linux.
void SetProcessPriority(ProcessPriority priority);
auto CurrentProcessPriority() -> ProcessPriority;

// Applies the active priority policy to the calling worker thread (called by
// persistent pool workers whenever ProcessPriorityGeneration() advances).
void TuneWorkerThread();
auto ProcessPriorityGeneration() -> uint64_t;

// Applies the active priority / EcoQoS policy to a child tool this process
// waits on (lld). On Windows `process` is the child's process HANDLE; on POSIX
// called in the forked child before execv (with `process == nullptr`). Best
// effort.
void TuneChild(void* process);

// Capture a priority-tuned linker. A nonzero Windows CPU budget limits only the
// suspended child before it starts, keeping worker counts out of recorded PDB
// command lines.
struct ProcessOutput;
[[nodiscard]]
auto TryCaptureLinker(const std::vector<std::string>& arguments, std::size_t cpuBudget)
    -> std::expected<ProcessOutput, std::string>;

// Runs `spawn` (a fork + exec) so the child keeps this process's own priority.
// Linux nice is per thread and a forked child inherits the forking thread's, so
// on a pool worker lowered by TuneWorkerThread the fork runs on a helper
// thread started at SetProcessPriority (at the process's priority) instead;
// elsewhere `spawn` runs on the calling thread. Only for the user's programs
// (CaptureProcess `user_program`: `agni run` / `test` / `bench` / `fuzz`),
// never for toolchain children, which keep the lowered nice.
void RunAtProcessPriority(const std::function<void()>& spawn);

} // namespace Agni
