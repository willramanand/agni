#pragma once

namespace crux
{

struct Unit;
class DeclarationRecovery;

// H3.2a (spec section 15 rule 2): packed fields are cleanup-free (dropping one
// would need a reference to an under-aligned place).
void CheckPackedFields(Unit& unit, DeclarationRecovery& recovery);

} // namespace crux
