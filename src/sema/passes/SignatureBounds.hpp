#pragma once

#include "sema/passes/DeclarationRecovery.hpp"

namespace Agni
{

struct Program;
// While declaration signatures are incomplete, queue uses of generic instances
// and aliases. Once all conformances are known, reproject fields and validate
// both queues at their original use sites.
void BeginSignatureBounds(Program& program);
auto ResolvePendingSignatureBounds(Program& program) -> SemaBailKind;

} // namespace Agni
