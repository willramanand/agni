#ifndef AGNI_SRC_DRIVER_LINK_INPUTS_H_
#define AGNI_SRC_DRIVER_LINK_INPUTS_H_
#include <string>
#include <vector>

namespace crux {
struct SharedDependencies;
struct SharedDependencyPlan;

// Preserve partition and native archive order. A successful std bundle
// appears at the first bundled unit, with whole-archive flags on ELF.
std::vector<std::string> OrderLinkInputs(const SharedDependencyPlan& plan,
                                         const SharedDependencies& shared,
                                         bool coff_indexed_bundle,
                                         bool use_persistent_link_cache);
}  // namespace crux
#endif  // AGNI_SRC_DRIVER_LINK_INPUTS_H_
