#pragma once

namespace Agni
{
// A body was skipped using facts that no longer suffice. Abandon the attempt
// before publishing output, then repeat once with every body available.
struct SummaryStale
{
};
} // namespace Agni
