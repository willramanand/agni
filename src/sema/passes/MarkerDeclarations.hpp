#pragma once

namespace Agni {

struct ConformanceDecl;
struct Unit;
class DeclarationRecovery;
bool IsMarkerOverride(const Unit& unit, const ConformanceDecl& declaration);
void RegisterMarkerOverrides(Unit& unit, DeclarationRecovery& recovery);

}  // namespace Agni
