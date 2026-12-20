#pragma once

#include "sema/passes/declaration_recovery.h"

namespace crux
{

struct Program;
// While declaration signatures are incomplete, queue uses of generic instances
// and aliases. Once all conformances are known, reproject fields and validate
// both queues at their original use sites.
void BeginSignatureBounds(Program& program);
auto ResolvePendingSignatureBounds(Program& program) -> SemaBailKind;

} // namespace crux
