#pragma once

#include <expected>

#include "model/SummaryStale.hpp"

namespace Agni {
struct FileSession;
struct FilePlan;
struct Program;
struct BodySummaries;

// --emit-obj has no link step, store or input manifest. Preserve backend
// eligibility, mandatory LLVM fallback and one output per CGU.
[[nodiscard]] std::expected<int, SummaryStale> EmitObjects(
    FileSession& session, const FilePlan& file_plan, Program& program,
    const BodySummaries* summaries);
}  // namespace Agni
