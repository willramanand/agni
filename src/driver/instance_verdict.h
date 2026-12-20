#ifndef AGNI_SRC_DRIVER_INSTANCE_VERDICT_H_
#define AGNI_SRC_DRIVER_INSTANCE_VERDICT_H_

#include <cstdint>

namespace Agni {

struct Program;
struct Partition;
class Instantiator;

// Apply verdict reuse within the placement diagnostic scope. Only a completed
// recheck without diagnostics may write a new verdict record.
void CheckInstanceVerdicts(Program& program, const Instantiator& inst,
                           Partition& result, uint64_t* borrow_work);

}  // namespace Agni

#endif  // AGNI_SRC_DRIVER_INSTANCE_VERDICT_H_
