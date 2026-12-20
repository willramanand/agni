#ifndef AGNI_SRC_DRIVER_CHECKED_ACTIONS_H_
#define AGNI_SRC_DRIVER_CHECKED_ACTIONS_H_
#include <expected>
#include <optional>

#include "model/SummaryStale.hpp"

namespace Agni {
struct FileSession;
struct FilePlan;
struct BuildIdentity;
struct Program;
struct NoopProbe;
struct BodySummaries;
struct WarmRecheck;
class OutputGuard;

// A result completes the command. Only the empty case proceeds to code
// generation. Strict policy checks precede any return of a cached build.
[[nodiscard]] std::expected<std::optional<int>, SummaryStale> RunCheckedActions(
    FileSession& session, const FilePlan& file_plan, Program& program,
    const BuildIdentity& build_identity, const NoopProbe& input_probe,
    OutputGuard& output_guard, WarmRecheck& warm,
    const BodySummaries* summaries);
}  // namespace Agni
#endif  // AGNI_SRC_DRIVER_CHECKED_ACTIONS_H_
