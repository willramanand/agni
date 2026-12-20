#ifndef AGNI_SRC_SEMA_TYPES_CONSTRUCTION_H_
#define AGNI_SRC_SEMA_TYPES_CONSTRUCTION_H_

#include <string>
#include <vector>

#include "source/Span.hpp"

namespace Agni {

struct Type;
struct Program;
struct Unit;
struct Structure;
struct Enumeration;

// R4c c5 (D471): `Pair<u8, u64>` -> the instance of template Pair for these
// arguments: an ordinary nominal type named `mod.Pair<u8, u64>` (argument names
// are canonical type names), made once, whose fields re-resolve the template's
// written field types with each parameter bound to its argument. Instances over
// type parameters (`Opt<T>` inside a generic body) are check-only shapes
// (opaque fields); builds refuse them outside a template (slice 2).
Type InstantiateType(Program& program, const Structure* structure,
                     const Enumeration* enumeration, std::vector<Type> args,
                     Unit* use = nullptr, Span use_span = {});

// Refresh annotations after a template's delayed annotation pass.
void CopyInstanceAnnotations(Structure& instance, const Structure& generic);
void CopyInstanceAnnotations(Enumeration& instance, const Enumeration& generic);

// Empty for supported atomic values and unresolved parameters.
std::string AtomicLockFree(const Program& program, const Type& value);

Type MakeTuple(Program& program, Unit* use, std::vector<Type> elements,
               Span span);

Type ResolveResultShape(Program& program, const Unit& unit, const Type& result,
                        Span span);

}  // namespace Agni

#endif  // AGNI_SRC_SEMA_TYPES_CONSTRUCTION_H_
