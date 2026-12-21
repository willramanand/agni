#pragma once
#include <string>
#include <vector>

namespace Agni
{
struct SharedDependencies;
struct SharedDependencyPlan;

// Preserve partition and native archive order. A successful std bundle
// appears at the first bundled unit, with whole-archive flags on ELF.
auto OrderLinkInputs(const SharedDependencyPlan& plan, const SharedDependencies& shared, bool coffIndexedBundle,
                     bool usePersistentLinkCache) -> std::vector<std::string>;
} // namespace Agni
