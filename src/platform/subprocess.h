#ifndef AGNI_SRC_PLATFORM_SUBPROCESS_H_
#define AGNI_SRC_PLATFORM_SUBPROCESS_H_

#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace crux {

// `timeout_ms` 0 = wait forever; else a child still running at the deadline is
// killed and this returns "<tool> timed out" (H1.6b, D524). `tool` (P2 a6): a
// toolchain child the build waits on (lld): Windows opts it out of EcoQoS like
// this process (TuneChild); never set for the user's own program.
[[nodiscard]] std::expected<int, std::string> TryRunProcess(
    const std::vector<std::string>& arguments, unsigned timeout_ms = 0,
    bool tool = false);
// Wave R6: remove once callers use Try*
int RunProcess(const std::vector<std::string>& arguments,
               unsigned timeout_ms = 0, bool tool = false);
struct ProcessOutput {
  int exit_code;
  std::string out, err;
  bool truncated = false;
};
// Captures stdout and stderr, each up to `limit` bytes (then `truncated`).
// Unbounded by default: the children are the compiler (diagnostic JSON grows
// with the project, and a cut envelope is unparseable) and the user's own
// program. Callers that excerpt output pass a limit. `tail` keeps the last
// `limit` bytes instead of the first (a fuzzer's final crash report ends its
// output). `input` (when given) is the child's whole standard input, handed
// over through a temporary file. `unset_environment` (when given) names
// variables the child must not inherit, and `set_environment` (when given)
// variables it sees with the given values; built for the child alone so this
// process's environment is never mutated (safe under parallel worker threads).
// `watch` (when given) sees the child's stdout as it is written, in chunks, on
// a helper thread (polled every 50 ms; the last chunk before this returns):
// live progress (`agni test`). `tune_priority`: apply the active `--priority` /
// EcoQoS policy to the child via `TuneChild`; for toolchain children only (the
// linker). Never set for the user's programs (`agni run` / `test` / `bench`,
// the unit-test binary): a lowered test program starves under host load and its
// timing tests fail. `user_program`: the child is the user's own program (run /
// test / bench / fuzz binary): it is started at this process's own priority
// even from a lowered pool worker thread (RunAtProcessPriority). Other
// children (clang, git, llvm-symbolizer, ...) inherit the calling thread's
// priority as before, so --priority keeps lowering them.
[[nodiscard]] std::expected<ProcessOutput, std::string> TryCaptureProcess(
    const std::vector<std::string>& arguments, size_t limit = SIZE_MAX,
    bool tail = false, unsigned timeout_ms = 0,
    const std::string* input = nullptr,
    const std::vector<std::string>* unset_environment = nullptr,
    const std::vector<std::pair<std::string, std::string>>* set_environment =
        nullptr,
    const std::function<void(std::string_view)>* watch = nullptr,
    bool tune_priority = false, bool user_program = false);

// Wave R6: remove once callers use Try*
ProcessOutput CaptureProcess(
    const std::vector<std::string>& arguments, size_t limit = SIZE_MAX,
    bool tail = false, unsigned timeout_ms = 0,
    const std::string* input = nullptr,
    const std::vector<std::string>* unset_environment = nullptr,
    const std::vector<std::pair<std::string, std::string>>* set_environment =
        nullptr,
    const std::function<void(std::string_view)>* watch = nullptr,
    bool tune_priority = false, bool user_program = false);

}  // namespace crux

#endif  // AGNI_SRC_PLATFORM_SUBPROCESS_H_
