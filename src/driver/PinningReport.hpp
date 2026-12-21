#pragma once

namespace Agni
{
struct Program;
struct Source;
enum class PinningFailure
{
    Stop,
    Collect
};

// Report each new unit diagnostic exactly once in the root stream.
// Returns true when no new pinning diagnostics were emitted.
auto ReportPinning(const Program& program, Source& source, PinningFailure failure = PinningFailure::Stop) -> bool;
} // namespace Agni
