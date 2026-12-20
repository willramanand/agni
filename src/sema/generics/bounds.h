#ifndef AGNI_SRC_SEMA_GENERICS_BOUNDS_H_
#define AGNI_SRC_SEMA_GENERICS_BOUNDS_H_

#include <vector>

namespace Agni {

struct AssociatedType;
struct GenericParam;
struct Program;
struct Unit;

// Local bounds (const-for and associated types) use the active worker buffer.
// Declaration bounds also synchronize prebound traits and report deprecations.
enum class BoundSite { kType, kFunction, kRefStruct, kLocal };
void ResolveBounds(Program& program, Unit& unit,
                   std::vector<GenericParam>& generics, BoundSite site);
// Resolve once in the interface's defining unit. Only serial checks may
// populate this cache. A null result means the associated type is unbounded.
const GenericParam* AssociatedTypeBound(Program& program, Unit& owner,
                                        const AssociatedType& associated);

}  // namespace Agni

#endif  // AGNI_SRC_SEMA_GENERICS_BOUNDS_H_
