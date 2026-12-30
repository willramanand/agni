#include "driver/PartitionStrategy.hpp"

#include <optional>

#include "partition/CodegenUnits.hpp"
#include "platform/Environment.hpp"

namespace Agni
{

auto GetO2Cgus() -> O2Cgus
{
    // D-P2.30: per-module CGUs by default; read once (a build partitions twice:
    // emit + build).
    static const O2Cgus k_Value = []
    {
        const auto k_RawEnv = TryEnvironmentValue("AGNI_INTERNAL_O2_CGUS");
        return k_RawEnv && *k_RawEnv && **k_RawEnv == "whole" ? O2Cgus::Whole : O2Cgus::Module;
    }();
    return k_Value;
}
auto O2CgusName(O2Cgus strategy) -> const char*
{
    return strategy == O2Cgus::Whole ? "whole" : "module";
}
auto GetInstancePlacement() -> InstancePlacement
{
    // Read once (a build partitions more than once: emit + build).
    static const InstancePlacement k_Value = []
    {
        const auto k_RawEnv = TryEnvironmentValue("AGNI_INTERNAL_INSTANCES");
        return k_RawEnv && *k_RawEnv && **k_RawEnv == "copies" ? InstancePlacement::Copies : InstancePlacement::Owned;
    }();
    return k_Value;
}

} // namespace Agni
