#pragma once

#include <cstddef>
#include <vector>

namespace crux
{
struct PassReport;
struct Program;
struct StagedBodies;

enum class BodyCheckStatus
{
    Completed,
    Stopped
};

// Run the semantic phase over the installed edits, including deferred calls
// against unchanged units. Completed may still have recoverable diagnostics.
// Cancellation propagates. All semantic scopes end before the caller can
// check loans, roll back or commit.
[[nodiscard]]
auto CheckDirtyBodies(Program& program, StagedBodies& edits, const std::vector<std::size_t>& orderedDirty,
                      bool executable, const PassReport* report) -> BodyCheckStatus;
} // namespace crux
