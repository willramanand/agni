#ifndef AGNI_SRC_LOWERING_API_EMIT_H_
#define AGNI_SRC_LOWERING_API_EMIT_H_

#include <cstddef>
#include <string>

#include "lowering/api/options.h"

namespace crux {

struct Program;
struct Partition;
// The textual IR of CGU `cgu` of `partition` (partition/partition.h): what
// --emit-llvm writes as `ir/<cgu>.ll` and the sink check compares with the
// module LLVM built.
std::string llvm_ir(const Program& program, const Partition& partition,
                    size_t cgu, const LoweringOptions& options = {});

}  // namespace crux

#endif  // AGNI_SRC_LOWERING_API_EMIT_H_
