#pragma once

#include "sema/passes/DeclarationRecovery.hpp"

namespace Agni
{

struct Program;
struct Unit;
// Verify explicit Copy and Plain promises in declaration order.
auto CheckCapabilityPromises(const Program& program, const Unit& unit) -> SemaBailKind;
// Report missing public promises only when the caller enables the preview.
void PreviewCapabilityPromises(const Program& program);

} // namespace Agni
