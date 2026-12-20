#ifndef AGNI_SRC_LOWERING_API_LOWER_H_
#define AGNI_SRC_LOWERING_API_LOWER_H_

#include <cstddef>

namespace crux {
struct Program;
struct LoweringOptions;
struct Partition;
}  // namespace crux

namespace crux::lowering {
class IrTypes;
class Sink;
struct IrCounts;

// Lowers CGU `cgu` of `partition` (partition/partition.h) into `sink`
// (crux::llvm_ir passes a TextSink, LowerToLlvm an LlvmSink); `types` (fresh
// per CGU) owns every IR type the sink sees. Returns what was emitted
// (IrCounts).
IrCounts Lower(const Program& program, const Partition& partition, size_t cgu,
               const LoweringOptions& options, IrTypes& types, Sink& sink);
}  // namespace crux::lowering

#endif  // AGNI_SRC_LOWERING_API_LOWER_H_
