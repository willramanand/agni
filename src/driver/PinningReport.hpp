#pragma once

namespace Agni {
struct Program;
struct Source;
enum class PinningFailure { kStop, kCollect };

// Report each new unit diagnostic exactly once in the root stream.
// Returns true when no new pinning diagnostics were emitted.
bool ReportPinning(Program& program, Source& source,
                   PinningFailure failure = PinningFailure::kStop);
}  // namespace Agni
