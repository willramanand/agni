#pragma once
#include <expected>
#include <optional>

#include "model/SummaryStale.hpp"

namespace Agni
{
struct FileSession;
struct FilePlan;
struct BuildIdentity;
struct Program;
struct NoopProbe;
struct BodySummaries;
struct FnReusePlan;
struct WarmRecheck;
class OutputGuard;

// A result completes the command. Only the empty case proceeds to code
// generation. Strict policy checks precede any return of a cached build.
[[nodiscard]]
auto RunCheckedActions(FileSession& session, const FilePlan& filePlan, Program& program,
                       const BuildIdentity& buildIdentity, const NoopProbe& inputProbe, OutputGuard& outputGuard,
                       WarmRecheck& warm, const BodySummaries* summaries, const FnReusePlan* fnReusePlan = nullptr)
    -> std::expected<std::optional<int>, SummaryStale>;
} // namespace Agni
