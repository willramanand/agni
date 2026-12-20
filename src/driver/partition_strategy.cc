#include "driver/partition_strategy.h"

#include <optional>

#include "partition/CodegenUnits.hpp"
#include "platform/Environment.hpp"

namespace Agni {

O2Cgus GetO2Cgus() {
  // D-P2.30: per-module CGUs by default; read once (a build partitions twice:
  // emit + build).
  static const O2Cgus kValue = [] {
    const auto raw_env = TryEnvironmentValue("AGNI_INTERNAL_O2_CGUS");
    return raw_env && *raw_env && **raw_env == "whole" ? O2Cgus::kWhole
                                                       : O2Cgus::kModule;
  }();
  return kValue;
}
const char* O2CgusName(O2Cgus strategy) {
  return strategy == O2Cgus::kWhole ? "whole" : "module";
}
InstancePlacement GetInstancePlacement() {
  // Read once (a build partitions more than once: emit + build).
  static const InstancePlacement kValue = [] {
    const auto raw_env = TryEnvironmentValue("AGNI_INTERNAL_INSTANCES");
    return raw_env && *raw_env && **raw_env == "copies"
               ? InstancePlacement::kCopies
               : InstancePlacement::kOwned;
  }();
  return kValue;
}

}  // namespace Agni
