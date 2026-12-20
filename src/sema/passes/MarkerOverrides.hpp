#pragma once

namespace crux
{

struct Unit;
class DeclarationRecovery;

// Report redundant `impl unsafe Share / Transfer / ReloadSafe` declarations in
// shipped std units when the target type already satisfies the marker structurally.
void CheckRedundantMarkerOverrides(Unit& unit, DeclarationRecovery& recovery);

} // namespace crux
