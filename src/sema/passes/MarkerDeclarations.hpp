#pragma once

namespace Agni
{

struct ConformanceDecl;
struct Unit;
class DeclarationRecovery;
auto IsMarkerOverride(const Unit& unit, const ConformanceDecl& declaration) -> bool;
void RegisterMarkerOverrides(Unit& unit, DeclarationRecovery& recovery);

} // namespace Agni
