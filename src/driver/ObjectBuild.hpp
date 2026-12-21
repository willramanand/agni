#pragma once

#include <expected>

#include "model/SummaryStale.hpp"

namespace Agni
{
struct FileSession;
struct FilePlan;
struct Program;
struct BodySummaries;

// --emit-obj has no link step, store or input manifest. Preserve backend
// eligibility, mandatory LLVM fallback and one output per CGU.
[[nodiscard]]
auto EmitObjects(FileSession& session, const FilePlan& filePlan, Program& program, const BodySummaries* summaries)
    -> std::expected<int, SummaryStale>;
} // namespace Agni
