#ifndef AGNI_SRC_DRIVER_PINNING_REPORT_H_
#define AGNI_SRC_DRIVER_PINNING_REPORT_H_

namespace crux {
struct Program;
struct Source;
enum class PinningFailure { kStop, kCollect };

// Report each new unit diagnostic exactly once in the root stream.
// Snapshot construction needs to inspect failures before choosing fallback.
void ReportPinning(Program& program, Source& source,
                   PinningFailure failure = PinningFailure::kStop);
}  // namespace crux

#endif  // AGNI_SRC_DRIVER_PINNING_REPORT_H_
