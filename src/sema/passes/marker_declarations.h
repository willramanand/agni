#ifndef AGNI_SRC_SEMA_PASSES_MARKER_DECLARATIONS_H_
#define AGNI_SRC_SEMA_PASSES_MARKER_DECLARATIONS_H_

namespace crux {

struct ConformanceDecl;
struct Unit;
class DeclarationRecovery;
bool IsMarkerOverride(const Unit& unit, const ConformanceDecl& declaration);
void RegisterMarkerOverrides(Unit& unit, DeclarationRecovery& recovery);

}  // namespace crux

#endif  // AGNI_SRC_SEMA_PASSES_MARKER_DECLARATIONS_H_
