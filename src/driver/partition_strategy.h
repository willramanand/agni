#ifndef AGNI_SRC_DRIVER_PARTITION_STRATEGY_H_
#define AGNI_SRC_DRIVER_PARTITION_STRATEGY_H_

#include "partition/CodegenUnits.hpp"

namespace Agni {

// AGNI_INTERNAL_O2_CGUS=whole selects a single module. The returned
// strategy name participates in persistent cache keys.
enum class O2Cgus { kWhole, kModule };
O2Cgus GetO2Cgus();
const char* O2CgusName(O2Cgus strategy);

// Read AGNI_INTERNAL_INSTANCES once, on the first build eligible for shards.
InstancePlacement GetInstancePlacement();

}  // namespace Agni

#endif  // AGNI_SRC_DRIVER_PARTITION_STRATEGY_H_
