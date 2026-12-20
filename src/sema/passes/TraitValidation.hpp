#pragma once

#include <cstddef>
#include <functional>

#include "sema/passes/DistinctTypes.hpp"

namespace Agni
{

class DeclarationRecovery;
class PhaseUnits;
struct Program;

// Build and settle the nominal capability graph, verify marker overrides and
// capability promises, recheck deferred bounds, validate generic instance
// arrays, check packed fields, and validate distinct types and backed enums.
void CheckTraits(Program& program, const PhaseUnits& units, DeclarationRecovery& recovery,
                 bool previewCapabilityPromises,
                 const std::function<DistinctTypeRangeChecks(size_t)>& rangeChecks = {});

} // namespace Agni
